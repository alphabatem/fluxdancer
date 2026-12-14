#include "fd_diff_shadow.h"
#include <stdlib.h>

static fd_bank_t bank;
static void (*emit)( void *, struct fd_diff_write const * );
static enum fd_diff_kind expected_kind;
static ulong expected_base;

static void
check( void * ctx, struct fd_diff_write const * w ) {
  FD_TEST( w->kind==expected_kind && w->base_version==expected_base );
  emit( ctx, w );
}

static void
write_key( uchar before, uchar after, enum fd_diff_kind kind, ulong base ) {
  uchar key[32] = {1}, prior[256] = {before}, post[256] = {after};
  fd_acc_t a = { .lamports=1, .prior_lamports=1, .data_len=256, .prior_data_len=256,
                 .data=post, .prior_data=prior };
  expected_kind=kind; expected_base=base;
  fd_diff_capture_account( &bank, key, &a, 0UL, 0 );
}

int
main( int argc, char ** argv ) {
  fd_boot( &argc, &argv );
  FD_TEST( argc==3 && !fd_diff_shadow_join( argv[1], 0UL, 2UL ) );
  int intra=atoi(argv[2]);
  bank.f.slot=20; bank.bank_seq=1;
  fd_diff_shadow_bank( FD_SHADOW_BEGIN, &bank, 0, NULL );
  emit=fd_diff_capture->emit; fd_diff_capture->emit=check;
  write_key( 0, 1, FD_DIFF_FULL, 0 );
  fd_diff_shadow_bank( FD_SHADOW_COMPLETE, &bank, 0, NULL );
  bank.f.slot=21; bank.bank_seq=2;
  fd_diff_shadow_bank( FD_SHADOW_BEGIN, &bank, 1, NULL );
  write_key( 1, 2, FD_DIFF_PATCH, 2 );
  write_key( 2, 3, intra ? FD_DIFF_PATCH : FD_DIFF_FULL, intra ? 5UL : 0UL );
  bank.bank_seq=3;
  fd_diff_shadow_bank( FD_SHADOW_BEGIN, &bank, 1, NULL );
  write_key( 1, 4, FD_DIFF_FULL, 0 );
  fd_diff_shadow_bank( FD_SHADOW_DEAD, &bank, 0, NULL );
  bank.bank_seq=2;
  write_key( 3, 5, FD_DIFF_FULL, 0 );
  write_key( 8, 9, FD_DIFF_FULL, 0 ); /* Unknown preimage on the winning bank. */
  fd_diff_shadow_bank( FD_SHADOW_COMPLETE, &bank, 0, NULL );
  fd_diff_shadow_bank( FD_SHADOW_ROOT, &bank, 0, NULL );
  fd_halt();
  return 0;
}
