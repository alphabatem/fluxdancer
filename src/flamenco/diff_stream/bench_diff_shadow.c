#include "fd_diff_shadow.h"
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>

static fd_bank_t bank;
static char const * journal;
static ulong count;

static void
writes( uchar id, ulong n ) {
  uchar key[32] = { id }, data[2][4096] = {{0}};
  fd_acc_t a = { .lamports=1, .prior_lamports=1, .data_len=4096, .prior_data_len=4096 };
  for( ulong i=0; i<n && fd_diff_capture; i++ ) {
    a.prior_data = data[i&1]; a.data = data[(i+1)&1];
    a.data[0] = (uchar)(a.prior_data[0]+1);
    fd_diff_capture_account( &bank, NULL, key, &a, id ? i : ULONG_MAX, !id );
  }
}

static void *
executor( void * unused FD_PARAM_UNUSED ) {
  FD_TEST( !fd_diff_shadow_join( journal, 1UL, 2UL ) );
  writes( 1, count );
  return NULL;
}

int
main( int argc, char ** argv ) {
  fd_boot( &argc, &argv );
  FD_TEST( argc==3 );
  journal=argv[1]; count=strtoul( argv[2], NULL, 10 );
  FD_TEST( count && !fd_diff_shadow_join( journal, 0UL, 2UL ) );
  bank.bank_seq=1; bank.f.slot=100;
  fd_diff_shadow_bank( FD_SHADOW_BEGIN, &bank, 0, NULL );
  long start=fd_log_wallclock();
  pthread_t thread;
  FD_TEST( !pthread_create( &thread, NULL, executor, NULL ) );
  writes( 0, count );
  FD_TEST( !pthread_join( thread, NULL ) );
  long elapsed=fd_log_wallclock()-start;
  fd_diff_shadow_bank( FD_SHADOW_COMPLETE, &bank, 0, NULL );
  printf( "%lu attempted writes, %.0f writes/s over two native lanes\n",
          2UL*count, 2.e9*(double)count/(double)elapsed );
  fd_halt();
  return 0;
}
