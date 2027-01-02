#include "fd_diff_shadow.h"
#include "../runtime/fd_hashes.h"
#include "../runtime/tests/fd_svm_mini.h"
#include <fcntl.h>
#include <pthread.h>
#include <stdlib.h>
#include <unistd.h>

static fd_bank_t bank;
static fd_accdb_t * db;
static fd_accdb_t * peer;
static uchar const key[32] = { 0xBB };
static char const * journal;
static int fd, intra;
static ulong capacity;

static ulong
read_word( ulong off ) {
  ulong v;
  FD_TEST( pread( fd, &v, sizeof(v), (off_t)off )==sizeof(v) );
  return v;
}

/* Verify the exact bytes a reader sees against an independently selected base. */
static void
write_key( ulong lane, int before, int after, enum fd_diff_kind kind ) {
  ulong head = read_word( 256UL+32UL*lane );
  fd_acc_t a = fd_accdb_write_one( db, bank.accdb_fork_id, key );
  a.lamports = after>=0;
  a.data_len = a.lamports ? 256UL : 0UL;
  if( a.lamports ) { memset( a.data, 0, a.data_len ); a.data[0] = (uchar)after; }
  a.commit = 1;
  fd_diff_capture_account( &bank, db, key, &a, 0UL, 0 );
  fd_accdb_unwrite_one( db, &a );
  uchar record[512];
  ulong end = read_word( 256UL+32UL*lane ), sz=end-head;
  FD_TEST( read_word( 280UL+32UL*lane )==end );
  FD_TEST( sz<=sizeof(record) && sz>=120UL );
  FD_TEST( pread( fd, record, sz, (off_t)(4096UL+lane*capacity+head) )==(long)sz );
  uint len = FD_LOAD( uint, record );
  FD_TEST( record[4]==kind && FD_LOAD( ulong, record+24 )==bank.bank_seq && len<=sz );
  if( kind==FD_DIFF_FULL || kind==FD_DIFF_DELETE ) {
    FD_TEST( !FD_LOAD( ulong, record+32 ) );
    if( kind==FD_DIFF_FULL ) FD_TEST( len==376 && record[120]==(uchar)after );
    return;
  }
  uchar image[256] = { (uchar)before }, owner[32] = {0};
  fd_lthash_value_t hash;
  fd_hashes_account_lthash_simple( key, owner, 1UL, 0, image, sizeof(image), &hash );
  FD_TEST( FD_LOAD( ulong, record+32 )==FD_DIFF_PREIMAGE_BASE && len>=152 );
  FD_TEST( !memcmp( record+120, hash.bytes, 32 ) );
  if( kind==FD_DIFF_META ) { FD_TEST( len==152 && before==after ); return; }
  fd_diff_t diff;
  fd_diff_batch_t batch;
  fd_diff_update_t run;
  ulong image_sz=sizeof(image);
  FD_TEST( !fd_diff_decode( record+152, len-152UL, &diff, &batch, 1, &run, 1 ) );
  FD_TEST( !fd_diff_apply( &batch, image, &image_sz, sizeof(image) ) );
  FD_TEST( image_sz==256 && image[0]==(uchar)after );
  fd_hashes_account_lthash_simple( key, owner, 1UL, 0, image, sizeof(image), &hash );
  FD_TEST( memcmp( record+120, hash.bytes, 32 ) );
}

static void *
other_lane( void * unused FD_PARAM_UNUSED ) {
  FD_TEST( !fd_diff_shadow_join( journal, 1UL, 2UL ) );
  write_key( 1UL, 30, 40, FD_DIFF_PATCH );
  return NULL;
}

static void
branch( fd_accdb_fork_id_t parent, ulong slot, ulong parent_seq ) {
  bank.parent_accdb_fork_id = parent;
  bank.accdb_fork_id = fd_accdb_attach_child( db, parent );
  bank.bank_seq++;
  bank.f.slot = slot;
  fd_diff_shadow_bank( FD_SHADOW_BEGIN, &bank, parent_seq, NULL );
}

static void
check_committed_ranges( ulong len, uint mask ) {
  ulong chunk = 1UL<<fd_accdb_copy_lg( len );
  ulong offsets[] = { 0UL, chunk-8UL, chunk-1UL, chunk, 2UL*chunk-9UL, 4UL*chunk, 9UL*chunk, len-1UL, 0UL };
  for( ulong i=0UL; i<sizeof(offsets)/sizeof(ulong); i++ ) {
    fd_accdb_t * writer = i==4UL || i==5UL ? peer : db;
    fd_acc_t a = fd_accdb_write_one( writer, bank.accdb_fork_id, key );
    FD_TEST( a.data_len==len );
    a.data[ offsets[i] ]++;
    if( i==2UL ) { fd_accdb_unwrite_one( writer, &a ); continue; }
    a.commit = 1;
    if( writer==peer ) {
      /* Two writes on another lane must invalidate the first lane's cache. */
      a._clean_chunks = mask & ~(1U<<(offsets[i]/chunk));
      fd_accdb_unwrite_one( writer, &a );
      continue;
    }
    ulong head = read_word( 256UL );
    a._clean_chunks = fd_diff_capture_account( &bank, writer, key, &a, i, 0 );
    fd_lthash_value_t hash;
    uchar digest[32];
    fd_hashes_account_lthash_simple( key, a.prior_owner, a.prior_lamports, a.prior_executable, a.prior_data, a.prior_data_len, &hash );
    FD_TEST( pread( fd, digest, 32UL, (off_t)(4096UL+head+120UL) )==32L );
    FD_TEST( !memcmp( digest, hash.bytes, 32UL ) );
    fd_accdb_unwrite_one( writer, &a );
  }
}

static void
check_feed( void ) {
  ulong head = read_word( 256UL );
  uchar hash[32] = {1}, prev[32] = {2};
  fd_acc_t acc = { .pubkey={3}, .lamports=77UL };
  bank.f.parent_slot = 9UL;
  bank.f.txn_count = 12UL;
  bank.f.block_height = 87UL;
  struct fd_diff_capture * active = fd_diff_capture;
  struct fd_diff_capture verifier = {0};
  fd_diff_capture = &verifier;
  fd_diff_shadow_reward( &bank, &acc, FD_SHADOW_FEE, 7UL );
  FD_TEST( read_word( 256UL )==head );
  fd_diff_capture = active;
  fd_diff_shadow_bank( FD_SHADOW_BASELINE, &bank, 0UL, hash );
  fd_diff_shadow_slot( 42UL );
  fd_diff_shadow_reward( &bank, &acc, FD_SHADOW_STAKING, 7UL );
  fd_diff_shadow_block( &bank, hash, prev, -17L );
  fd_diff_shadow_bank( FD_SHADOW_ROOT, &bank, 123UL, hash );
  uchar b[608];
  FD_TEST( read_word( 256UL )==head+sizeof(b) );
  FD_TEST( pread( fd, b, sizeof(b), (off_t)(4096UL+head) )==sizeof(b) );
  FD_TEST( b[4]==FD_SHADOW_BASELINE && b[5]==1 && b[56]==1 );
  FD_TEST( b[124]==FD_SHADOW_SLOT && FD_LOAD( ulong, b+136 )==42UL );
  FD_TEST( b[244]==FD_SHADOW_REWARD && b[245]==FD_SHADOW_STAKING && b[296]==3 );
  FD_TEST( FD_LOAD( ulong, b+280 )==7UL && FD_LOAD( ulong, b+288 )==77UL );
  FD_TEST( b[364]==FD_SHADOW_BLOCK && b[416]==1 && b[448]==2 && FD_LOAD( long, b+480 )==-17L );
  FD_TEST( FD_LOAD( ulong, b+392 )==9UL && FD_LOAD( ulong, b+400 )==12UL && FD_LOAD( ulong, b+408 )==87UL );
  FD_TEST( b[492]==FD_SHADOW_ROOT && FD_LOAD( ulong, b+520 )==123UL );
}

static void
check_sparse_commit( fd_runtime_t * rt, ulong len, uint mask ) {
  static uchar expected[ 4264853UL ];
  static fd_txn_out_t out;
  uint prev = UINT_MAX;
  out.err.is_committable = 1;
  out.accounts.cnt = 1;
  out.accounts.is_writable[0] = out.accounts.account_acquired[0] = out.accounts.touched[0] = 1;
  memcpy( out.accounts.keys[0].uc, key, 32 );
  for( int i=0; i<=5; i++ ) {
    if( i==3 ) {
      uchar const missing[32] = { 0x9D };
      uchar const * keys[2] = { missing, key };
      int writable[2] = { 1, 1 };
      fd_acc_t discard[2];
      ulong copied = fd_accdb_metrics( peer )->bytes_copied;
      fd_accdb_acquire( peer, bank.accdb_fork_id, 2UL, keys, writable, discard );
      if( intra && len>(1UL<<20) ) FD_TEST( fd_accdb_metrics( peer )->bytes_copied==copied );
      FD_TEST( discard[1].data_len==len && !memcmp( discard[1].data, expected, len ) );
      discard[1].data[90000] ^= 1;
      fd_accdb_release( peer, 2UL, discard );
    }
    fd_acc_t a = fd_accdb_write_one( db, bank.accdb_fork_id, key );
    FD_TEST( !a._clean_chunks );
    if( i ) FD_TEST( a.data_len==len-(ulong)(i==5) && !memcmp( a.data, expected, a.data_len ) );
    if( intra && (i==2 || i==3) ) FD_TEST( a._cidx==prev );
    prev = a._cidx;
    if( i==5 ) { fd_accdb_unwrite_one( db, &a ); break; }
    a.lamports = 1;
    a.commit = 1;
    a.data_len = len - (ulong)(i==4);
    if( !i ) memset( a.data, 0, a.data_len );
    if( i==1 ) {
      memset( a.data+(1UL<<fd_accdb_copy_lg( len ))-1UL, 1, 2 );
      a.data[a.data_len-1] = 2;
    }
    out.accounts.account[0] = &a;
    out.accounts.is_bundle = i==3;
    fd_diff_capture_txn( &bank, rt, &out, (ulong)i );
    uint clean = i==1 ? (mask>>1)&~3U : i==2 ? mask : 0U;
    FD_TEST( a._clean_chunks==(intra ? clean : 0U) );
    if( i==3 ) a.data[90000] = 3;
    memcpy( expected, a.data, a.data_len );
    fd_accdb_unwrite_one( db, &a );
  }
  if( intra && len>(1UL<<20) ) check_committed_ranges( len-1UL, mask );
}

static void
check_demo_overrun( void ) {
  ulong reserved = read_word( 280UL );
  FD_TEST( pwrite( fd, &capacity, sizeof(capacity), 256L )==sizeof(capacity) );
  fd_diff_shadow_slot( 55UL );
  FD_TEST( read_word( 280UL )==reserved );
  FD_TEST( read_word( 64UL )==1UL && read_word( 256UL )==capacity );
  FD_TEST( pwrite( fd, &capacity, sizeof(capacity), 264L )==sizeof(capacity) );
  fd_diff_shadow_slot( 56UL );
  FD_TEST( read_word( 256UL )==capacity+120UL && fd_diff_capture );
  FD_TEST( read_word( 280UL )==capacity+120UL );
}

int
main( int argc, char ** argv ) {
  fd_svm_mini_limits_t limits[1];
  fd_svm_mini_limits_default( limits )->accdb_joiner_cnt = 2;
  fd_svm_mini_t * mini = fd_svm_test_boot( &argc, &argv, limits );
  FD_TEST( argc==3 );
  journal=argv[1]; intra=atoi(argv[2]);
  fd=open( journal, O_RDWR );
  FD_TEST( fd>=0 && !fd_diff_shadow_join( journal, 0UL, 2UL ) );
  capacity=read_word( 16UL );
  fd_svm_mini_params_t params[1];
  ulong root_idx=fd_svm_mini_reset( mini, fd_svm_mini_params_default( params ) );
  db=mini->runtime->accdb;
  void * mem = aligned_alloc( fd_accdb_align(), fd_accdb_footprint( mini->accdb_max_live_slots, 0 ) );
  peer = fd_accdb_join( fd_accdb_new( mem, fd_accdb_shmem_join( mini->accdb_shmem_mem ), mini->accdb_fd, 0UL, NULL, NULL, 0UL, 0 ) );
  FD_TEST( peer );
  fd_accdb_fork_id_t root=fd_svm_mini_bank( mini, root_idx )->accdb_fork_id;
  branch( root, 1, 0 );
  write_key( 0, -1, 10, FD_DIFF_FULL );
  fd_accdb_fork_id_t common=bank.accdb_fork_id;
  branch( common, 2, 1 );
  write_key( 0, 10, 20, FD_DIFF_PATCH );
  write_key( 0, intra ? 20 : 10, 30, FD_DIFF_PATCH );
  write_key( 0, intra ? 30 : 10, 30, intra ? FD_DIFF_META : FD_DIFF_PATCH );
  branch( bank.accdb_fork_id, 3, 2 );
  branch( bank.accdb_fork_id, 4, 3 );
  branch( bank.accdb_fork_id, 100004, 4 );
  pthread_t thread;
  FD_TEST( !pthread_create( &thread, NULL, other_lane, NULL ) && !pthread_join( thread, NULL ) );
  check_sparse_commit( mini->runtime, (1UL<<20)-3UL, UINT_MAX );
  check_sparse_commit( mini->runtime, 4264853UL, 0x1FFFFU );
  branch( common, 100004, 1 );
  write_key( 0, 10, 50, FD_DIFF_PATCH );
  write_key( 0, 50, -1, FD_DIFF_DELETE );
  write_key( 0, intra ? -1 : 10, 60, intra ? FD_DIFF_FULL : FD_DIFF_PATCH );
  static uchar prior[FD_RUNTIME_ACC_SZ_MAX], data[sizeof(prior)];
  ulong const sizes[] = { 1UL<<19, 4264853UL, 8UL<<20, (8UL<<20)+1UL, sizeof(prior) };
  for( ulong i=0; i<157; i++ ) data[16*i] = 1;
  fd_acc_t sparse = { .lamports=1, .prior_lamports=1, .data=data, .data_len=sizeof(data), .prior_data=prior, .prior_data_len=sizeof(prior) };
  for( ulong i=0; i<3UL*(sizeof(sizes)/sizeof(*sizes)); i++ ) {
    sparse.prior_data_len = sparse.data_len = sizes[i/3UL];
    prior[65536] = data[65536] = (uchar)i;
    prior[sparse.data_len-1UL] = data[sparse.data_len-1UL] = (uchar)i;
    ulong head = read_word( 256UL );
    fd_diff_capture_account( &bank, db, key, &sparse, 0UL, 0 );
    FD_TEST( read_word( 256UL )==head+fd_ulong_align_up( 120UL+32UL+76UL+157UL*9UL, 8UL ) );
    fd_lthash_value_t hash;
    uchar digest[32];
    fd_hashes_account_lthash_simple( key, sparse.prior_owner, 1UL, 0, prior, sparse.data_len, &hash );
    FD_TEST( pread( fd, digest, 32UL, (off_t)(4096UL+head+120UL) )==32L );
    FD_TEST( !memcmp( digest, hash.bytes, 32UL ) );
  }
  /* Overflow the exact run limit with sparse edits across all 128 pages. */
  ulong sz = (1UL<<19)-3UL;
  sparse.prior_data_len = sparse.data_len = sz;
  for( ulong i=0; i<1025UL; i++ ) data[2*i] = 1;
  for( ulong i=4096UL; i<sz; i+=4096UL ) data[i] ^= 1;
  data[sz-1UL] = 1;
  ulong head = read_word( 256UL );
  fd_diff_capture_account( &bank, db, key, &sparse, 0UL, 0 );
  static uchar record[72UL<<10];
  ulong len = read_word( 256UL )-head;
  FD_TEST( len>152UL && len<=sizeof(record) );
  FD_TEST( pread( fd, record, len, (off_t)(4096UL+head) )==(long)len && record[4]==FD_DIFF_PATCH );
  fd_diff_t diff;
  fd_diff_batch_t batch;
  fd_diff_update_t runs[128];
  FD_TEST( !fd_diff_decode( record+152, FD_LOAD( uint, record )-152UL, &diff, &batch, 1, runs, 128 ) );
  FD_TEST( batch.update_cnt==128UL );
  FD_TEST( !fd_diff_apply( &batch, prior, &sz, sizeof(prior) ) && sz==sparse.data_len && !memcmp( prior, data, sz ) );
  for( ulong i=0; i<sz; i+=128UL ) data[i] ^= 1;
  head = read_word( 256UL );
  fd_diff_capture_account( &bank, db, key, &sparse, 0UL, 0 );
  FD_TEST( read_word( 256UL )==head+fd_ulong_align_up( 120UL+sz, 8UL ) );
  FD_TEST( pread( fd, record, 5, (off_t)(4096UL+head) )==5 && record[4]==FD_DIFF_FULL );
  if( fd_diff_shadow_feed() ) check_feed();
  if( read_word( 56UL )==1UL ) check_demo_overrun();
  FD_TEST( !read_word( 40UL ) );
  close( fd );
  fd_diff_capture=NULL;
  free( mem );
  fd_svm_test_halt( mini );
  return 0;
}
