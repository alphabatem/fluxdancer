/* One warm-account bank. Include signature checks and v3 journal writes
   in the CPU timing, with setup and signing outside it. */
#include "fd_diff_shadow.h"
#include "../runtime/tests/fd_svm_mini.h"
#include "../runtime/fd_executor.h"
#include "../runtime/fd_system_ids.h"
#include "../runtime/program/fd_bpf_loader_program.h"
#include "../../ballet/txn/fd_txn_build.h"
#include "../../disco/fd_txn_p.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

FD_IMPORT_BINARY( elf, "src/ballet/sbpf/fixtures/hello_solana_program.so" );

#define TXN_MAX 2304UL
static fd_txn_p_t txns[ TXN_MAX ];
static fd_txn_out_t out;
static fd_pubkey_t const program = {{ 0xCC }};
static fd_sha512_t sha[1];

static long
cpu_ns( void ) {
  struct timespec t;
  FD_TEST( !clock_gettime( CLOCK_THREAD_CPUTIME_ID, &t ) );
  return t.tv_sec*1000000000L+t.tv_nsec;
}

static void
join_scratch_journal( void ) {
  char path[] = "/tmp/fd-diff-peak-XXXXXX";
  int fd = mkstemp( path );
  ulong cap = 32UL<<20;
  ulong header[] = { 0x3357444853444646UL, 2UL, cap, 1UL, 0UL, 0UL, 1UL };
  FD_TEST( fd>=0 && !ftruncate( fd, (off_t)(4096UL+2UL*cap) ) );
  FD_TEST( write( fd, header, sizeof(header) )==sizeof(header) && !close( fd ) );
  int err = fd_diff_shadow_join( path, 1UL, 2UL );
  FD_TEST( !unlink( path ) && !err );
}

static void
make_txn( ulong i, ulong calls, fd_hash_t const * hash, fd_pubkey_t const * payer,
          fd_pubkey_t const * buffer, uchar const seed[32] ) {
  fd_txn_builder_t b[1];
  FD_TEST( fd_txn_builder_new( b, calls+1 ) && fd_txn_builder_fee_payer_set( b, payer ) );
  fd_txn_builder_blockhash_set( b, hash );
  for( ulong j=0; j<calls; j++ ) {
    FD_TEST( fd_txn_builder_instr_open( b, &program, &i, sizeof(i) ) );
    fd_txn_builder_instr_close( b );
  }
  uchar ix[17] = { [0]=FD_BPF_INSTR_WRITE, [8]=1, [16]=(uchar)(1+i/8) };
  if( !calls ) {
    FD_STORE( uint,  ix,   2U );
    FD_STORE( ulong, ix+4, 1000UL );
    FD_TEST( fd_txn_builder_instr_open( b, &fd_solana_system_program_id, ix, 12UL ) );
    FD_TEST( fd_txn_builder_instr_account_push( b, payer, FD_TXN_ACCT_CAT_WRITABLE ) );
  } else FD_TEST( fd_txn_builder_instr_open( b, &fd_solana_bpf_loader_upgradeable_program_id, ix, sizeof(ix) ) );
  FD_TEST( fd_txn_builder_instr_account_push( b, buffer, FD_TXN_ACCT_CAT_WRITABLE ) );
  if( calls ) FD_TEST( fd_txn_builder_instr_account_push( b, payer, FD_TXN_ACCT_CAT_SIGNER ) );
  fd_txn_builder_instr_close( b );
  fd_txn_p_t * tx = txns+i;
  FD_TEST( fd_txn_build_p( b, tx ) );
  fd_txn_builder_delete( b );
  fd_txn_t * m = TXN(tx);
  FD_TEST( fd_txn_parse( tx->payload, tx->payload_sz, m, NULL ) && m->signature_cnt==1 );
  fd_ed25519_sign( tx->payload+m->signature_off, tx->payload+m->message_off, tx->payload_sz-m->message_off, payer->uc, seed, sha );
}

static void
prepare( fd_svm_mini_t * mini, fd_bank_t * root, ulong cnt, ulong calls ) {
  fd_accdb_t * db = mini->runtime->accdb;
  fd_accdb_fork_id_t fork = root->accdb_fork_id;
  fd_acc_t pr = fd_accdb_write_one( db, fork, program.uc );
  memcpy( pr.owner, fd_solana_bpf_loader_program_id.uc, 32 );
  memcpy( pr.data, elf, elf_sz );
  pr.data_len = elf_sz;
  pr.executable = 1;
  pr.commit = 1;
  pr.lamports = 1000000000UL;
  fd_accdb_unwrite_one( db, &pr );

  ulong const sizes[8] = { 165, 3762, 3762, 8192, 4096, 15360, 4096, 165 };
  for( ulong k=0; k<8; k++ ) {
    fd_pubkey_t payer, buffer = { .ul={0xBBUL+k} };
    uchar seed[32] = { (uchar)(0x30+k) };
    fd_ed25519_public_from_private( payer.uc, seed, sha );
    fd_svm_mini_add_lamports( mini, fork, &payer, 1000000000UL );
    fd_acc_t rw = fd_accdb_write_one( db, fork, buffer.uc );
    fd_bpf_state_t state = { .discriminant=FD_BPF_STATE_BUFFER };
    state.inner.buffer.has_authority_address = 1;
    state.inner.buffer.authority_address = payer;
    ulong n;
    memset( rw.data, 0, sizes[k] );
    FD_TEST( !fd_bpf_state_encode( &state, rw.data, sizes[k], &n ) && n==BUFFER_METADATA_SIZE );
    memcpy( rw.owner, fd_solana_bpf_loader_upgradeable_program_id.uc, 32 );
    rw.data_len = sizes[k];
    rw.lamports = 1000000000UL;
    rw.commit = 1;
    fd_accdb_unwrite_one( db, &rw );
    for( ulong i=k; i<cnt; i+=8 )
      make_txn( i, calls/cnt+(ulong)(i<calls%cnt), &root->f.poh, &payer, &buffer, seed );
  }
}

int
main( int argc, char ** argv ) {
  ulong calls = fd_env_strip_cmdline_ulong( &argc, &argv, "--calls", NULL, 3500UL );
  ulong cnt   = fd_env_strip_cmdline_ulong( &argc, &argv, "--txns", NULL, 600UL );
  ulong transfers = fd_env_strip_cmdline_ulong( &argc, &argv, "--transfers", NULL, 0UL );
  ulong cache = fd_env_strip_cmdline_contains( &argc, &argv, "--signer-cache" )
                ? FD_ED25519_VERIFIER_TXN_CACHE : FD_ED25519_VERIFIER_CACHE_OFF;
  FD_TEST( transfers<cnt && cnt<=TXN_MAX && calls>=cnt-transfers && calls<=6*(cnt-transfers) );
  fd_svm_mini_limits_t limits[1];
  fd_svm_mini_limits_default( limits )->max_txn_per_slot = fd_ulong_max( cnt, 1024UL );
  limits->max_accounts += 4UL*transfers;
  fd_svm_mini_t * mini = fd_svm_test_boot( &argc, &argv, limits );
  FD_TEST( argc==1 && fd_sha512_join( fd_sha512_new( sha ) ) );
  fd_svm_mini_params_t params[1];
  fd_svm_mini_params_default( params )->root_slot = 0UL;
  ulong genesis = fd_svm_mini_reset( mini, params );
  ulong r = fd_svm_mini_attach_child( mini, genesis, 1UL );
  fd_bank_t * root = fd_svm_mini_bank( mini, r );
  root->f.rbh_lamports_per_sig = 5000UL;
  prepare( mini, root, cnt-transfers, calls );
  for( ulong i=cnt-transfers; i<cnt; i++ ) {
    fd_pubkey_t payer, recipient = { .ul={0xDDUL,i} };
    uchar seed[32] = { [8]=1 };
    FD_STORE( ulong, seed, i );
    fd_ed25519_public_from_private( payer.uc, seed, sha );
    fd_svm_mini_add_lamports( mini, root->accdb_fork_id, &payer, 1000000000UL );
    fd_svm_mini_add_lamports( mini, root->accdb_fork_id, &recipient, 1000000000UL );
    make_txn( i, 0UL, &root->f.poh, &payer, &recipient, seed );
  }
  fd_svm_mini_freeze( mini, r );
  fd_svm_mini_advance_root( mini, r );
  fd_bank_t * bank = fd_svm_mini_bank( mini, fd_svm_mini_attach_child( mini, r, 2UL ) );
  join_scratch_journal();
  fd_diff_shadow_bank( FD_SHADOW_BEGIN, bank, root->bank_seq, NULL );
  void * mem = aligned_alloc( fd_ed25519_verifier_align(), fd_ed25519_verifier_footprint( cache ) );
  FD_TEST( mem );
  fd_ed25519_verifier_t * verifier = fd_ed25519_verifier_join( fd_ed25519_verifier_new( mem, cache, 0UL ) );
  FD_TEST( verifier );
  long start = cpu_ns();
  for( ulong i=0; i<cnt; i+=FD_ED25519_VERIFIER_GROUP ) {
    fd_txn_p_t const * batch[ FD_ED25519_VERIFIER_GROUP ];
    ulong n = fd_ulong_min( cnt-i, FD_ED25519_VERIFIER_GROUP );
    for( ulong j=0; j<n; j++ ) batch[j] = txns+i+j;
    FD_TEST( !fd_executor_txn_verify( verifier, batch, n ) );
  }
  long verified = cpu_ns();
  for( ulong i=0; i<cnt; i++ ) {
    fd_txn_in_t in = { .txn=txns+i, .index_in_slot=i };
    fd_runtime_prepare_and_execute_txn( mini->runtime, bank, &in, &out );
    FD_TEST( out.err.is_committable && !out.err.txn_err );
    fd_runtime_commit_txn( mini->runtime, bank, &in, &out );
    FD_TEST( out.err.is_committable && fd_diff_capture );
  }
  long done = cpu_ns();
  fd_diff_shadow_bank( FD_SHADOW_COMPLETE, bank, 0UL, NULL );
  FD_TEST( fd_diff_capture && *fd_diff_capture->sequence==3*cnt+2 );
  for( ulong i=cnt-transfers; i<cnt; i++ ) {
    uchar const * keys = txns[i].payload+TXN(txns+i)->acct_addr_off;
    FD_TEST( fd_accdb_lamports( mini->runtime->accdb, bank->accdb_fork_id, keys    )==999994000UL );
    FD_TEST( fd_accdb_lamports( mini->runtime->accdb, bank->accdb_fork_id, keys+32 )==1000001000UL );
  }
  printf( "txns=%lu cu=%lu records=%lu signer_hits=%lu verify_cpu_ms=%.2f execute_commit_cpu_ms=%.2f total_cpu_ms=%.2f\n",
          cnt, bank->f.total_compute_units_used, *fd_diff_capture->sequence, fd_ed25519_verifier_hit_cnt( verifier ),
          (double)(verified-start)/1e6, (double)(done-verified)/1e6, (double)(done-start)/1e6 );
  free( fd_ed25519_verifier_delete( fd_ed25519_verifier_leave( verifier ) ) );
  fd_diff_capture = NULL;
  fd_svm_test_halt( mini );
  return 0;
}
