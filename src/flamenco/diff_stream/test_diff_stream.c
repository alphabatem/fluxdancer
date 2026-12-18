#include "fd_diff_stream.h"
#undef NDEBUG
#include <assert.h>
#include <string.h>

/* Go Diff.Encode: grow + two overwrites, delete, then a terminal truncate. */
static uint8_t const golden[243] = {
  1,1,2,3,4,5,6,7,8,3, [10]=0xa1,[41]=0xaf,[42]=0xb1,[73]=0xbf,[74]=3,
  [76]=6,[80]=1,[84]='!', [85]=1,[89]=1,[93]='X', [94]=4,[98]=1,[102]='Y',
  [103]=0xc0,[135]=0xd0, [169]=0xe0,[201]=0xf0,[233]=1,[235]=2
};

static void
test_frame( void ) {
  uint8_t wire[sizeof(golden)+1], encoded[sizeof(golden)];
  fd_diff_update_t runs[4], decoded_runs[4];
  fd_diff_batch_t batches[3] = {
    { .account={0xa1,[31]=0xaf}, .program={0xb1,[31]=0xbf}, .updates=runs },
    { .account={0xc0}, .program={0xd0} },
    { .account={0xe0}, .program={0xf0}, .updates=runs+3 }
  };
  uint8_t const before[] = "abcdef", after[] = "aXcdYf!";
  assert( fd_diff_changes( before, 6, after, 7, runs, 4 )==3 );
  assert( fd_diff_changes( before, 6, before, 2, runs+3, 1 )==1 );
  batches[0].update_cnt = 3;
  batches[2].update_cnt = 1;
  fd_diff_t frame = { UINT64_C(0x0807060504030201), 3, batches };
  size_t sz = sizeof(golden);
  assert( fd_diff_encode( &frame, wire, sz )==sz && !memcmp( wire, golden, sz ) );
  assert( !fd_diff_encode( &frame, encoded, sz-1 ) );

  fd_diff_t decoded;
  fd_diff_batch_t decoded_batches[3];
  for( size_t cut=0; cut<sz; cut++ )
    assert( fd_diff_decode( wire, cut, &decoded, decoded_batches, 3, decoded_runs, 4 )==-1 );
  assert( fd_diff_decode( wire, sz+1, &decoded, decoded_batches, 3, decoded_runs, 4 )==-1 );
  assert( fd_diff_decode( wire, sz, &decoded, decoded_batches, 2, decoded_runs, 4 )==-1 );
  assert( fd_diff_decode( wire, sz, &decoded, decoded_batches, 3, decoded_runs, 3 )==-1 );
  assert( !fd_diff_decode( wire, sz, &decoded, decoded_batches, 3, decoded_runs, 4 ) );
  assert( decoded.slot==frame.slot && decoded.batch_cnt==3 );
  assert( fd_diff_encode( &decoded, encoded, sz )==sz && !memcmp( golden, encoded, sz ) );
  uint8_t data[8] = "abcdef";
  size_t len = 6;
  assert( !fd_diff_apply( decoded.batches, data, &len, sizeof(data) ) && len==7 && !memcmp( data, after, len ) );
  assert( !fd_diff_apply( decoded.batches+2, data, &len, sizeof(data) ) && len==2 && data[1]=='X' );
  assert( !fd_diff_apply( decoded.batches+1, data, &len, sizeof(data) ) && !len );
}

static void
test_run_boundaries( void ) {
  uint8_t zero[9217]={0}, changed[9217];
  fd_diff_update_t runs[2];
  for( size_t i=1; i<sizeof(changed)-1; i++ ) {
    memset( changed, 0xff, sizeof(changed) );
    changed[i]=0;
    assert( fd_diff_changes( zero, sizeof(zero), changed, sizeof(changed), runs, 2 )==2 );
    assert( runs[0].offset==0 && runs[0].length==i );
    assert( runs[1].offset==i+1 && runs[1].length==sizeof(changed)-i-1 );
    memset( changed, 0, sizeof(changed) );
    changed[i]=1;
    assert( fd_diff_changes( zero, sizeof(zero), changed, sizeof(changed), runs, 2 )==1 );
    assert( runs[0].offset==i && runs[0].length==1 );
  }
}

static void
test_limits( void ) {
  static uint8_t old_data[131072], new_data[131072];
  static fd_diff_update_t runs[UINT16_MAX];
  for( size_t i=0; i<sizeof(new_data); i+=2 ) new_data[i]=1;
  assert( fd_diff_changes( old_data, 131070, new_data, 131070, runs, UINT16_MAX )==UINT16_MAX );
  assert( fd_diff_changes( old_data, 131072, new_data, 131072, runs, UINT16_MAX+1U )==-1 );
  assert( fd_diff_changes( old_data, 8, old_data, 8, NULL, 0 )==0 );
  assert( fd_diff_changes( NULL, 0, NULL, 0, NULL, 0 )==0 );
  assert( fd_diff_changes( NULL, 0, old_data, 1, runs, 1 )==1 && runs[0].data==old_data );
  assert( fd_diff_changes( old_data, 1, NULL, 0, runs, 1 )==1 && !runs[0].length && !runs[0].offset );
  fd_diff_t frame = {0};
  uint8_t wire[80];
  assert( fd_diff_encode( &frame, wire, sizeof(wire) )==10 );
  assert( !fd_diff_decode( wire, 10, &frame, NULL, 0, NULL, 0 ) );
  wire[0]=0;
  assert( fd_diff_decode( wire, 10, &frame, NULL, 0, NULL, 0 )==-1 );
  wire[0]=2;
  assert( fd_diff_decode( wire, 10, &frame, NULL, 0, NULL, 0 )==-1 );
  frame.batch_cnt=256;
  assert( !fd_diff_encode( &frame, wire, sizeof(wire) ) );
  fd_diff_batch_t batch = { .update_cnt=65536U, .updates=runs };
  frame.batches=&batch;
  frame.batch_cnt=1;
  assert( !fd_diff_encode( &frame, wire, sizeof(wire) ) );
  runs[0]=(fd_diff_update_t){ 4, 1, (uint8_t const *)"x" };
  runs[1]=(fd_diff_update_t){ UINT32_MAX, 1, (uint8_t const *)"y" };
  batch.update_cnt=2;
  size_t len=1;
  uint8_t dst[5]="abcde";
  assert( fd_diff_apply( &batch, dst, &len, sizeof(dst) )==-1 && len==1 && !memcmp( dst,"abcde",5 ) );
  batch.update_cnt=1;
  assert( !fd_diff_apply( &batch, dst, &len, sizeof(dst) ) && len==5 && !memcmp( dst,"a\0\0\0x",5 ) );
}

int
main( void ) {
  test_frame();
  test_run_boundaries();
  test_limits();
  return 0;
}
