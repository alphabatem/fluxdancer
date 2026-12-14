#include "fd_diff_shadow.h"
#include "../../ballet/blake3/fd_blake3.h"
#include <fcntl.h>
#include <stdlib.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

/* Shared with shadow/ring.go. All words are little endian on the native x86 build. */
#define MAGIC 0x3157444853444646UL
#define KEYS 16384UL
#define BANKS 4096UL
#define DATA_OFF (4096UL + KEYS*8UL + BANKS*16UL)

struct cursor { ulong head, tail, joined, pad; };
struct journal {
  ulong magic, lanes, capacity, intra, sequence, fault;
  uchar pad[208];
  struct cursor lane[64];
};
struct record {
  uint size;
  uchar kind, flags, reserved[2];
  ulong sequence, slot, bank, base, txn, lamports;
  uchar key[32], owner[32];
};
FD_STATIC_ASSERT( sizeof(struct record)==120 && offsetof(struct journal,lane)==256, shadow_layout );

struct known { uchar key[32], owner[32], digest[32]; ulong bank, version, size, lamports; int executable; };
struct shadow {
  struct journal * j;
  struct cursor * lane;
  ulong * stamps;
  ulong (*parents)[2];
  uchar * data;
  ulong capacity;
  struct known known[4096];
  fd_acc_t const * account;
  ulong bucket;
  fd_diff_update_t runs[128];
  struct fd_diff_capture cap;
};
static __thread struct shadow * self;

static ulong
shadow_base( void * ctx, ulong bank, uchar const key[32], fd_acc_t const * acc ) {
  struct shadow * s = ctx;
  s->account = acc;
  ulong h = s->bucket = fd_hash( 0UL, key, 32UL );
  struct known const * k = &s->known[h & 4095UL];
  if( !k->version || !acc->prior_data || !acc->prior_lamports || memcmp( k->key, key, 32 ) ||
      k->version!=__atomic_load_n( &s->stamps[h & (KEYS-1)], __ATOMIC_ACQUIRE ) ) return 0UL;
  if( k->bank==bank && !s->j->intra ) return 0UL;
  if( k->bank!=bank ) {
    ulong * p = s->parents[bank & (BANKS-1)];
    if( __atomic_load_n( p, __ATOMIC_SEQ_CST )!=bank || __atomic_load_n( p+1, __ATOMIC_SEQ_CST )!=k->bank ||
        __atomic_load_n( p, __ATOMIC_SEQ_CST )!=bank ) return 0UL;
  }
  if( k->size!=acc->prior_data_len || k->lamports!=acc->prior_lamports ||
      k->executable!=!!acc->prior_executable || memcmp( k->owner, acc->prior_owner, 32 ) ) return 0UL;
  uchar digest[32];
  return !k->size || !memcmp( k->digest, fd_blake3_hash( acc->prior_data, k->size, digest ), 32 ) ? k->version : 0UL;
}

static void
append( struct shadow * s, struct record * r, struct fd_diff_write const * w ) {
  if( __atomic_load_n( &s->j->fault, __ATOMIC_RELAXED ) ) { fd_diff_capture=NULL; return; }
  ulong body = w ? w->full_sz : 0UL;
  if( w && (r->kind==FD_DIFF_PATCH || r->kind==FD_DIFF_DELETE) ) {
    body = 76UL;
    for( ulong i=0; i<w->batch.update_cnt; i++ ) body += 8UL+w->batch.updates[i].length;
  }
  ulong size = sizeof(*r)+body;
  ulong aligned = fd_ulong_align_up( size, 8 );
  ulong head = __atomic_load_n( &s->lane->head, __ATOMIC_RELAXED );
  ulong tail = __atomic_load_n( &s->lane->tail, __ATOMIC_ACQUIRE );
  ulong offset = head & (s->capacity-1);
  ulong pad = offset+aligned>s->capacity ? s->capacity-offset : 0UL;
  if( FD_UNLIKELY( head-tail+pad+aligned>s->capacity ) ) {
    FD_ATOMIC_CAS( &s->j->fault, 0UL, r->sequence );
    fd_diff_capture = NULL;
    return;
  }
  if( pad ) { FD_STORE( uint, s->data+offset, 0U ); offset=0UL; }
  r->size = (uint)size;
  uchar * dst = s->data+offset;
  memcpy( dst, r, sizeof(*r) );
  if( body && r->kind==FD_DIFF_FULL ) memcpy( dst+sizeof(*r), w->full, body );
  else if( body ) {
    fd_diff_t frame = { r->slot, 1, &w->batch };
    FD_TEST( fd_diff_encode( &frame, dst+sizeof(*r), body )==body );
  }
  __atomic_store_n( &s->lane->head, head+pad+aligned, __ATOMIC_RELEASE );
}

static void
shadow_emit( void * ctx, struct fd_diff_write const * w ) {
  struct shadow * s = ctx;
  struct record r = { .kind=(uchar)w->kind, .flags=(uchar)(w->executable | (w->is_block_write<<1)),
    .sequence=w->write_version, .slot=w->slot, .bank=w->bank_seq, .base=w->base_version,
    .txn=w->txn_index, .lamports=w->lamports };
  memcpy( r.key, w->batch.account, 32 ); memcpy( r.owner, w->batch.program, 32 );
  append( s, &r, w );
  if( FD_UNLIKELY( !fd_diff_capture ) ) return;
  ulong h = s->bucket;
  struct known * k = &s->known[h & 4095UL];
  memcpy( k->key, r.key, 32 ); memcpy( k->owner, r.owner, 32 );
  k->bank=r.bank; k->version=r.sequence; k->size=s->account->data_len;
  k->lamports=r.lamports; k->executable=w->executable;
  if( k->lamports && k->size && w->kind!=FD_DIFF_META )
    fd_blake3_hash( s->account->data, k->size, k->digest );
  s->account=NULL;
  __atomic_store_n( &s->stamps[h & (KEYS-1)], r.sequence, __ATOMIC_RELEASE );
}

void
fd_diff_shadow_bank( uint kind, fd_bank_t const * bank, ulong parent, uchar const * hash ) {
  struct shadow * s = self;
  if( !s || __atomic_load_n( &s->j->fault, __ATOMIC_RELAXED ) ) return;
  if( kind==FD_SHADOW_BEGIN ) {
    fd_diff_capture = &s->cap;
    ulong * p = s->parents[bank->bank_seq & (BANKS-1)];
    __atomic_store_n( p, 0UL, __ATOMIC_SEQ_CST );
    __atomic_store_n( p+1, parent, __ATOMIC_SEQ_CST );
    __atomic_store_n( p, bank->bank_seq, __ATOMIC_SEQ_CST );
  }
  struct record r = { .kind=(uchar)kind, .bank=bank->bank_seq, .slot=bank->f.slot, .base=parent,
                      .sequence=FD_ATOMIC_FETCH_AND_ADD( &s->j->sequence, 1UL )+1UL };
  if( hash ) memcpy( r.key, hash, 32 );
  append( s, &r, NULL );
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
  if( j->magic!=MAGIC || lane>=lanes || lanes!=j->lanes || lanes>64UL || j->intra>1UL ||
      cap<(32UL<<20) || cap>(1UL<<30) || !fd_ulong_is_pow2( cap ) ||
      DATA_OFF+lanes*cap!=(ulong)st.st_size || __atomic_load_n( &j->fault, __ATOMIC_ACQUIRE ) ) goto fail;
  struct shadow * s = calloc( 1, sizeof(*s) );
  if( !s ) goto fail;
  if( __atomic_exchange_n( &j->lane[lane].joined, 1UL, __ATOMIC_ACQ_REL ) ) { free(s); goto fail; }
  s->j=j; s->capacity=cap; s->lane=&j->lane[lane];
  s->stamps  = (ulong *)((uchar *)map+4096UL);
  s->parents = (ulong (*)[2])(s->stamps+KEYS);
  s->data    = (uchar *)map+DATA_OFF+lane*cap;
  s->cap = (struct fd_diff_capture){ s, &j->sequence, shadow_base, shadow_emit, s->runs, 128 };
  self=s; fd_diff_capture=lane ? &s->cap : NULL;
  return 0;
fail:
  munmap( map, (ulong)st.st_size );
  return -1;
}
