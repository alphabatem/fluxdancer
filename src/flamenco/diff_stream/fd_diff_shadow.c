#include "fd_diff_shadow.h"
#include "../runtime/fd_hashes.h"
#include "fd_diff_txn.h"
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* Shared with shadow/ring.go. All words are little endian on the native x86 build. */
#define MAGIC 0x3257444853444646UL
#define MAGIC_TXN 0x3357444853444646UL
#define DATA_OFF 4096UL

struct cursor { ulong head, tail, joined, reserved_end; };
struct journal {
  ulong magic, lanes, capacity, intra, sequence, fault, feed, demo, dropped;
  uchar pad[184];
  struct cursor lane[64];
};
struct record {
  uint size;
  uchar kind, flags, reserved[2];
  ulong sequence, slot, bank, base, txn, lamports;
  uchar key[32], owner[32];
};
FD_STATIC_ASSERT( sizeof(struct record)==120 && offsetof(struct journal,lane)==256, shadow_layout );

struct shadow {
  struct journal * j;
  struct cursor * lane;
  uchar * data;
  ulong capacity;
  uchar * txn_buf;
  fd_acc_t const * account;
  fd_diff_update_t runs[1024];
  struct fd_diff_capture cap;
  uchar large_key[32];
  uchar const * prev_data;
  ulong prev_seq, prev_len;
  fd_blake3_leaf_batch_t leaves[ FD_HASHES_LEAF_CACHE_BYTES/FD_BLAKE3_PRIVATE_BUF_MAX ];
};
static __thread struct shadow * self;

static ulong
shadow_base( void * ctx, ulong bank FD_PARAM_UNUSED, uchar const key[32] FD_PARAM_UNUSED, fd_acc_t const * acc ) {
  struct shadow * s = ctx;
  s->account = acc;
  return acc->prior_lamports ? FD_DIFF_PREIMAGE_BASE : 0UL;
}

static void
append( struct shadow * s, struct record * r, struct fd_diff_write const * w ) {
  if( __atomic_load_n( &s->j->fault, __ATOMIC_RELAXED ) ) { fd_diff_capture=NULL; return; }
  ulong body = w ? w->full_sz : 0UL;
  if( w && (r->kind==FD_DIFF_PATCH || r->kind==FD_DIFF_DELETE) ) {
    body = 76UL;
    for( ulong i=0; i<w->batch.update_cnt; i++ ) body += 8UL+w->batch.updates[i].length;
  }
  int hashed = r->kind==FD_DIFF_PATCH || r->kind==FD_DIFF_META;
  ulong size = sizeof(*r)+body+(hashed ? 32UL : 0UL);
  ulong aligned = fd_ulong_align_up( size, 8 );
  ulong head = __atomic_load_n( &s->lane->head, __ATOMIC_RELAXED );
  ulong tail = __atomic_load_n( &s->lane->tail, __ATOMIC_ACQUIRE );
  ulong offset = head & (s->capacity-1);
  ulong pad = offset+aligned>s->capacity ? s->capacity-offset : 0UL;
  if( FD_UNLIKELY( head-tail+pad+aligned>s->capacity ) ) {
    /* A disconnected demo can skip records. Never overwrite a borrowed record. */
    if( s->j->demo==1UL ) {
      FD_ATOMIC_FETCH_AND_ADD( &s->j->dropped, 1UL );
      return;
    }
    FD_ATOMIC_CAS( &s->j->fault, 0UL, r->sequence );
    fd_diff_capture = NULL;
    return;
  }
  /* Read-only followers must see the reservation before any lane bytes change. */
  ulong end = head+pad+aligned;
  __atomic_store_n( &s->lane->reserved_end, end, __ATOMIC_RELAXED );
  __atomic_thread_fence( __ATOMIC_RELEASE );
  if( pad ) { FD_STORE( uint, s->data+offset, 0U ); offset=0UL; }
  r->size = (uint)size;
  uchar * dst = s->data+offset;
  memcpy( dst, r, sizeof(*r) );
  dst += sizeof(*r);
  if( hashed ) {
    fd_acc_t const * a = s->account;
    ulong len = a->prior_data_len;
    fd_blake3_leaf_batch_t * cache = NULL;
    if( len>=(128UL<<10) && len<=FD_HASHES_LEAF_CACHE_BYTES/2UL ) cache = s->leaves + fd_ulong_pow2_up( len )/FD_BLAKE3_PRIVATE_BUF_MAX;
    /* Only repeated large writes borrow the tail of the smaller size classes. */
    else if( len>FD_HASHES_LEAF_CACHE_BYTES/2UL ) {
      if( !memcmp( s->large_key, r->key, 32UL ) ) cache = s->leaves + fd_ulong_sat_sub( FD_HASHES_LEAF_CACHE_BYTES, len )/FD_BLAKE3_PRIVATE_BUF_MAX;
      else memcpy( s->large_key, r->key, 32UL );
    }
    fd_blake3_leaf_cache_t memo = { .batches=cache };
    if( FD_UNLIKELY( cache ) ) {
      ulong lo=0UL, hi=ULONG_MAX;
      ulong seq = s->cap.parent_data ? 0UL : fd_accdb_last_change( w->db, a, &lo, &hi );
      if( hi!=ULONG_MAX && s->prev_seq && seq==s->prev_seq+2UL &&
          s->prev_data==a->prior_data && s->prev_len==len ) {
        /* Lamports precede the data. The first batch is buffered separately. */
        ulong batch = FD_BLAKE3_PRIVATE_BUF_MAX;
        ulong size  = fd_ulong_min( len, FD_HASHES_LEAF_CACHE_BYTES );
        memo.prefix = fd_ulong_sat_sub( (lo+sizeof(ulong))/batch, 1UL );
        memo.suffix = fd_ulong_sat_sub( (size+sizeof(ulong))/batch, (hi+sizeof(ulong)+batch-1UL)/batch );
      }
      s->prev_data = a->prior_data;
      s->prev_len  = len;
      s->prev_seq  = seq;
    }
    fd_hashes_account_digest( r->key, a->prior_owner, a->prior_lamports, a->prior_executable,
                              a->prior_data, len, dst, cache ? &memo : NULL );
    dst += 32UL;
  }
  if( body && (r->kind==FD_DIFF_FULL || r->kind==FD_SHADOW_TXN || r->kind==FD_SHADOW_BLOCK) ) memcpy( dst, w->full, body );
  else if( body ) {
    fd_diff_t frame = { r->slot, 1, &w->batch };
    FD_TEST( fd_diff_encode( &frame, dst, body )==body );
  }
  __atomic_store_n( &s->lane->head, end, __ATOMIC_RELEASE );
}

static void
shadow_emit( void * ctx, struct fd_diff_write const * w ) {
  struct shadow * s = ctx;
  struct record r = { .kind=(uchar)w->kind, .flags=(uchar)(w->executable | (w->is_block_write<<1)),
    .sequence=w->write_version, .slot=w->slot, .bank=w->bank_seq, .base=(w->kind==FD_DIFF_PATCH || w->kind==FD_DIFF_META) ? FD_DIFF_PREIMAGE_BASE : 0UL,
    .txn=w->txn_index, .lamports=w->lamports };
  memcpy( r.key, w->batch.account, 32 ); memcpy( r.owner, w->batch.program, 32 );
  append( s, &r, w );
  s->account=NULL;
}

static void
shadow_txn( void * ctx, fd_runtime_t * rt, fd_bank_t const * bank, fd_txn_in_t const * in, fd_txn_out_t const * out ) {
  struct shadow * s = ctx;
  struct record r = { .kind=FD_SHADOW_TXN, .bank=bank->bank_seq, .slot=bank->f.slot, .txn=in->index_in_slot,
                      .sequence=FD_ATOMIC_FETCH_AND_ADD( &s->j->sequence, 1UL )+1UL };
  ulong sz = fd_diff_txn_encode( s->txn_buf, FD_DIFF_TXN_MAX, rt, bank, in, out );
  if( FD_UNLIKELY( !sz ) ) { FD_ATOMIC_CAS( &s->j->fault, 0UL, r.sequence ); fd_diff_capture=NULL; return; }
  struct fd_diff_write body = { .full=s->txn_buf, .full_sz=sz };
  append( s, &r, &body );
}

void
fd_diff_shadow_bank( uint kind, fd_bank_t const * bank, ulong parent, uchar const * hash ) {
  struct shadow * s = self;
  if( !s || __atomic_load_n( &s->j->fault, __ATOMIC_RELAXED ) ) return;
  if( kind==FD_SHADOW_BEGIN ) fd_diff_capture = &s->cap;
  struct record r = { .kind=(uchar)kind, .bank=bank->bank_seq, .slot=bank->f.slot, .base=parent,
                      .sequence=FD_ATOMIC_FETCH_AND_ADD( &s->j->sequence, 1UL )+1UL };
  if( kind==FD_SHADOW_BASELINE ) r.flags = (uchar)s->j->feed;
  if( hash ) memcpy( r.key, hash, 32 );
  append( s, &r, NULL );
}

int
fd_diff_shadow_feed( void ) {
  return self && self->j->feed;
}

void
fd_diff_shadow_slot( ulong slot ) {
  struct record r = { .kind=FD_SHADOW_SLOT, .slot=slot,
                      .sequence=FD_ATOMIC_FETCH_AND_ADD( &self->j->sequence, 1UL )+1UL };
  append( self, &r, NULL );
}

void
fd_diff_shadow_block( fd_bank_t const * bank, uchar const * hash, uchar const * parent_hash, long timestamp ) {
  struct record r = { .kind=FD_SHADOW_BLOCK, .bank=bank->bank_seq, .slot=bank->f.slot, .base=bank->f.parent_slot,
                      .txn=bank->f.txn_count, .lamports=bank->f.block_height,
                      .sequence=FD_ATOMIC_FETCH_AND_ADD( &self->j->sequence, 1UL )+1UL };
  memcpy( r.key, hash, 32 );
  memcpy( r.owner, parent_hash, 32 );
  struct fd_diff_write body = { .full=(uchar const *)&timestamp, .full_sz=sizeof(timestamp) };
  append( self, &r, &body );
}

void
fd_diff_shadow_reward( fd_bank_t const * bank, fd_acc_t const * acc, uint kind, ulong amount ) {
  if( !fd_diff_shadow_feed() || fd_diff_capture!=&self->cap ) return;
  struct record r = { .kind=FD_SHADOW_REWARD, .flags=(uchar)kind, .bank=bank->bank_seq, .slot=bank->f.slot,
                      .txn=amount, .lamports=acc->lamports,
                      .sequence=FD_ATOMIC_FETCH_AND_ADD( &self->j->sequence, 1UL )+1UL };
  memcpy( r.key, acc->pubkey, 32 );
  append( self, &r, NULL );
}

int
fd_diff_shadow_join( char const * path, ulong lane, ulong lanes ) {
  int fd = open( path, O_RDWR|O_NOFOLLOW|O_CLOEXEC );
  if( fd<0 ) return -1;
  struct stat st;
  int ok = !fstat( fd, &st ) && S_ISREG( st.st_mode ) && st.st_size>=(long)DATA_OFF;
  void * map = ok ? mmap( NULL, (ulong)st.st_size, PROT_READ|PROT_WRITE, MAP_SHARED, fd, 0 ) : MAP_FAILED;
  close( fd );
  if( map==MAP_FAILED ) return -1;
  struct journal * j = map;
  ulong cap = j->capacity;
  int txns = j->magic==MAGIC_TXN;
  if( (!txns && j->magic!=MAGIC) || lane>=lanes || lanes!=j->lanes || lanes>64UL || j->intra>1UL || j->feed>(ulong)txns ||
      cap<(32UL<<20) || cap>(1UL<<30) || !fd_ulong_is_pow2( cap ) ||
      DATA_OFF+lanes*cap!=(ulong)st.st_size || __atomic_load_n( &j->fault, __ATOMIC_ACQUIRE ) ) goto fail;
  ulong parent_sz = j->intra ? 0UL : FD_RUNTIME_ACC_SZ_MAX;
  struct shadow * s = calloc( 1, sizeof(*s)+parent_sz+(txns && lane ? FD_DIFF_TXN_MAX : 0UL) );
  if( !s ) goto fail;
  if( __atomic_exchange_n( &j->lane[lane].joined, 1UL, __ATOMIC_ACQ_REL ) ) { free(s); goto fail; }
  s->j=j; s->capacity=cap; s->lane=&j->lane[lane];
  s->data    = (uchar *)map+DATA_OFF+lane*cap;
  s->cap = (struct fd_diff_capture){ s, &j->sequence, shadow_base, shadow_emit, s->runs, sizeof(s->runs)/sizeof(*s->runs), txns && lane ? shadow_txn : NULL, j->intra ? NULL : (uchar *)(s+1) };
  if( txns && lane ) s->txn_buf=(uchar *)(s+1)+parent_sz;
  self=s; fd_diff_capture=lane ? &s->cap : NULL;
  return 0;
fail:
  munmap( map, (ulong)st.st_size );
  return -1;
}
