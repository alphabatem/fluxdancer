#include "fd_diff_stream.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

enum { MAX_DATA = 262144 };
static uint8_t before[MAX_DATA], after[MAX_DATA], wire[5*MAX_DATA+128], dst[MAX_DATA];
static fd_diff_update_t runs[MAX_DATA/2+1], decoded_runs[MAX_DATA/2+1];

static void
bench( char const * name, size_t old_sz, size_t new_sz, size_t stride, size_t iters ) {
  memset( after, 0, new_sz );
  for( size_t i=0; stride && i<new_sz; i+=stride ) after[i]=1;
  fd_diff_batch_t batch = { .updates=runs }, decoded_batch;
  fd_diff_t frame = { 42, 1, &batch }, decoded;
  size_t bytes=0;
  clock_t start=clock();
  for( size_t i=0; i<iters; i++ ) {
    int cnt=fd_diff_changes( before, old_sz, after, new_sz, runs, MAX_DATA/2+1 );
    if( cnt<0 ) abort();
    if( !cnt ) continue;
    batch.update_cnt=(size_t)cnt;
    bytes=fd_diff_encode( &frame, wire, sizeof(wire) );
    if( !bytes ) abort();
  }
  double ns=(double)(clock()-start)*1e9/((double)CLOCKS_PER_SEC*(double)iters);
  printf( "%-16s %7zu B  diff+encode %9.1f ns  wire %7zu B", name, new_sz, ns, bytes );
  if( !bytes ) { puts(""); return; }
  start=clock();
  for( size_t i=0; i<iters; i++ ) {
    size_t len=old_sz;
    if( fd_diff_decode( wire, bytes, &decoded, &decoded_batch, 1, decoded_runs, MAX_DATA/2+1 ) ||
        fd_diff_apply( &decoded_batch, dst, &len, sizeof(dst) ) || len!=new_sz ) abort();
  }
  ns=(double)(clock()-start)*1e9/((double)CLOCKS_PER_SEC*(double)iters);
  printf( "  decode+apply %9.1f ns\n", ns );
}

int
main( void ) {
  bench( "token sparse",  165,   165,   80,   2000000 );
  bench( "4K unchanged",  4096,  4096,  0,     500000 );
  bench( "4K sparse",     4096,  4096,  1009,  300000 );
  bench( "4K dense",      4096,  4096,  1,     100000 );
  bench( "4K fragmented", 4096,  4096,  2,      10000 );
  bench( "64K sparse",    65536, 65536, 8191,   30000 );
  bench( "256K sparse",  262144,262144,131091,   7500 );
  bench( "4K grow",       4096,  4160,  0,     300000 );
  bench( "4K shrink",     4096,  4032,  0,     300000 );
  return 0;
}
