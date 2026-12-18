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

#define TXNS 64
#define FAILED (TXNS-3)
#define IMAGE (BUFFER_METADATA_SIZE+(128UL<<10))

struct replica {
  fd_pubkey_t key;
  uchar owner[32], data[IMAGE];
  ulong size, lamports, version;
  int executable;
};

struct probe {
  struct replica accounts[2];
  ulong bank_seq, txn_index, sequence, counts[4];
  ulong patch_wire_bytes, patched_image_bytes;
  uint seen;
  int verify;
};

static fd_txn_p_t txns[TXNS];
static fd_txn_out_t out;
static fd_pubkey_t payer;
static fd_pubkey_t const buffer = {{ 0xBB }};
static uchar const seed[32] = { 0x31 };

static struct replica *
lookup( struct probe * p, uchar const key[32] ) {
  if( !memcmp( key, p->accounts[0].key.uc, 32 ) ) return p->accounts;
  FD_TEST( !memcmp( key, p->accounts[1].key.uc, 32 ) );
  return p->accounts+1;
}

static ulong
base( void * ctx, ulong bank_seq, uchar const key[32], fd_acc_t const * acc ) {
  struct probe * p = ctx;
  FD_TEST( bank_seq==p->bank_seq );
  struct replica const * a = lookup( p, key );
  if( p->verify && a->lamports && a->version ) {
    FD_TEST( acc->prior_lamports==a->lamports && !!acc->prior_executable==a->executable );
    FD_TEST( !memcmp( acc->prior_owner, a->owner, 32 ) && acc->prior_data_len==a->size );
    FD_TEST( !a->size || !memcmp( acc->prior_data, a->data, a->size ) );
  }
  return a->version;
}

static void
receive( void * ctx, struct fd_diff_write const * w ) {
  struct probe * p = ctx;
  struct replica * a = lookup( p, w->batch.account );
  FD_TEST( w->base_version==a->version && w->write_version>a->version );
  FD_TEST( w->slot==2UL && w->bank_seq==p->bank_seq && w->txn_index==p->txn_index );
  uint bit = 1U<<(uint)(a-p->accounts);
  FD_TEST( !(p->seen & bit) );
  p->seen |= bit;
  a->version = w->write_version;
  p->counts[w->kind]++;
  if( w->kind==FD_DIFF_PATCH || w->kind==FD_DIFF_DELETE ) {
    uchar wire[IMAGE+128];
    fd_diff_t diff = { w->slot, 1UL, &w->batch };
    ulong sz = fd_diff_encode( &diff, wire, sizeof(wire) );
    FD_TEST( sz );
    if( p->verify ) {
      fd_diff_batch_t batch;
      fd_diff_update_t runs[32];
      FD_TEST( !fd_diff_decode( wire, sz, &diff, &batch, 1, runs, 32 ) );
      FD_TEST( !fd_diff_apply( &batch, a->data, &a->size, IMAGE ) );
      if( w->kind==FD_DIFF_PATCH ) {
        p->patch_wire_bytes += sz;
        p->patched_image_bytes += a->size;
      }
    }
  }
  if( !p->verify ) return;
  if( w->kind==FD_DIFF_FULL ) {
    FD_TEST( w->full_sz<=IMAGE );
    if( w->full_sz ) memcpy( a->data, w->full, w->full_sz );
    a->size = w->full_sz;
  }
  memcpy( a->owner, w->batch.program, 32 );
  a->lamports = w->lamports;
  a->executable = w->executable;
}

static void
make_transactions( fd_hash_t const * hash ) {
  fd_sha512_t sha[1];
  FD_TEST( fd_sha512_join( fd_sha512_new( sha ) ) );
  fd_ed25519_public_from_private( payer.uc, seed, sha );
  for( ulong i=0UL; i<TXNS; i++ ) {
    int transfer = i<2 || i==TXNS-1;
    fd_txn_builder_t builder[1];
    FD_TEST( fd_txn_builder_new( builder, i==3 ? 2UL : 1UL ) && fd_txn_builder_fee_payer_set( builder, &payer ) );
    fd_txn_builder_blockhash_set( builder, hash );
    fd_txn_p_t * tx = txns+i;
    fd_txn_t * meta = TXN(tx);
    uchar ix[16+256] = {0};
    ulong len = 12;
    if( transfer ) {
      FD_STORE( uint, ix, 2U );
      FD_STORE( ulong, ix+4, i==TXNS-1 ? 2000000UL : 1000UL+i );
    } else if( i==TXNS-2 ) {
      FD_STORE( uint, ix, FD_BPF_INSTR_CLOSE );
      len = 4;
    } else {
      int dense = i==FAILED-1;
      ulong count = dense ? 256UL : 1UL;
      FD_STORE( uint, ix, FD_BPF_INSTR_WRITE );
      FD_STORE( uint, ix+4, i==FAILED ? (uint)IMAGE : 0U );
      FD_STORE( ulong, ix+8, count );
      if( dense ) {
        for( ulong j=1; j<256; j+=2 ) ix[16+j] = 1;
      } else ix[16] = (uchar)i;
      len = 16UL+count;
    }
    FD_TEST( fd_txn_builder_instr_open( builder, transfer ? &fd_solana_system_program_id : &fd_solana_bpf_loader_upgradeable_program_id, ix, len ) );
    FD_TEST( fd_txn_builder_instr_account_push( builder, transfer ? &payer : &buffer, FD_TXN_ACCT_CAT_WRITABLE ) );
    FD_TEST( fd_txn_builder_instr_account_push( builder, transfer ? &buffer : &payer, FD_TXN_ACCT_CAT_WRITABLE ) );
    if( i==TXNS-2 ) FD_TEST( fd_txn_builder_instr_account_push( builder, &payer, FD_TXN_ACCT_CAT_SIGNER ) );
    fd_txn_builder_instr_close( builder );
    if( i==3 ) {
      FD_STORE( uint, ix+4, 200U );
      FD_TEST( fd_txn_builder_instr_open( builder, &fd_solana_bpf_loader_upgradeable_program_id, ix, len ) );
      FD_TEST( fd_txn_builder_instr_account_push( builder, &buffer, FD_TXN_ACCT_CAT_WRITABLE ) );
      FD_TEST( fd_txn_builder_instr_account_push( builder, &payer, FD_TXN_ACCT_CAT_SIGNER ) );
      fd_txn_builder_instr_close( builder );
    }
    FD_TEST( fd_txn_build_p( builder, tx ) );
    FD_TEST( fd_txn_parse( tx->payload, tx->payload_sz, meta, NULL ) );
    fd_ed25519_sign( tx->payload+meta->signature_off, tx->payload+meta->message_off,
                     tx->payload_sz-meta->message_off, payer.uc, seed, sha );
    FD_TEST( meta->signature_cnt==1 && !fd_ed25519_verify( tx->payload+meta->message_off, tx->payload_sz-meta->message_off,
                                                          tx->payload+meta->signature_off, tx->payload+meta->acct_addr_off, sha ) );
  }
}

static void
check_account( fd_svm_mini_t * mini, fd_bank_t * bank, struct replica const * a ) {
  fd_acc_t ro = fd_accdb_read_one( mini->runtime->accdb, bank->accdb_fork_id, a->key.uc );
  FD_TEST( ro.lamports==a->lamports && ro.data_len==a->size && !!ro.executable==a->executable );
  FD_TEST( !a->lamports || !memcmp( ro.owner, a->owner, 32 ) );
  FD_TEST( !a->size || !memcmp( ro.data, a->data, a->size ) );
  fd_accdb_unread_one( mini->runtime->accdb, &ro );
}

static long
thread_ns( void ) {
  struct timespec ts;
  FD_TEST( !clock_gettime( CLOCK_THREAD_CPUTIME_ID, &ts ) );
  return ts.tv_sec*1000000000L+ts.tv_nsec;
}

static long
replay( fd_svm_mini_t * mini, int enabled, int verify, long * cpu_ns ) {
  fd_svm_mini_params_t params[1];
  fd_svm_mini_params_default( params )->root_slot = 0UL;
  ulong genesis = fd_svm_mini_reset( mini, params );
  ulong root = fd_svm_mini_attach_child( mini, genesis, 1UL );
  fd_bank_t * parent = fd_svm_mini_bank( mini, root );
  parent->f.rbh_lamports_per_sig = 5000UL;
  fd_svm_mini_freeze( mini, root );
  fd_svm_mini_advance_root( mini, root );
  ulong child = fd_svm_mini_attach_child( mini, root, 2UL );
  fd_bank_t * bank = fd_svm_mini_bank( mini, child );
  if( !txns[0].payload_sz ) make_transactions( &parent->f.poh );
  fd_svm_mini_add_lamports( mini, bank->accdb_fork_id, &payer, 1000000000UL );
  fd_acc_t rw = fd_accdb_write_one( mini->runtime->accdb, bank->accdb_fork_id, buffer.uc );
  fd_bpf_state_t state = { .discriminant=FD_BPF_STATE_BUFFER };
  state.inner.buffer.has_authority_address = 1;
  state.inner.buffer.authority_address = payer;
  ulong written;
  rw.data_len = verify ? IMAGE : BUFFER_METADATA_SIZE+256UL;
  memset( rw.data, 0, rw.data_len );
  FD_TEST( !fd_bpf_state_encode( &state, rw.data, rw.data_len, &written ) && written==BUFFER_METADATA_SIZE );
  memcpy( rw.owner, fd_solana_bpf_loader_upgradeable_program_id.uc, 32 );
  rw.lamports = 1000000000UL;
  rw.commit = 1;
  fd_accdb_unwrite_one( mini->runtime->accdb, &rw );

  struct probe p = { .bank_seq=bank->bank_seq, .verify=verify };
  p.accounts[0].key = payer;
  p.accounts[1].key = buffer;
  fd_diff_update_t runs[32];
  struct fd_diff_capture cap = { &p, &p.sequence, base, receive, runs, 32, NULL, NULL };
  fd_diff_capture = enabled ? &cap : NULL;
  if( enabled==2 ) {
    FD_TEST( !fd_diff_shadow_join( getenv( "FD_DIFF_SHADOW_JOURNAL" ), 1UL, 2UL ) );
    fd_diff_shadow_bank( FD_SHADOW_BEGIN, bank, fd_svm_mini_bank( mini, root )->bank_seq, NULL );
  }
  long start_cpu = thread_ns(), start = fd_log_wallclock();
  for( ulong i=0; i<TXNS; i++ ) {
    fd_txn_in_t in = { .txn=txns+i, .index_in_slot=i };
    p.seen = 0U;
    p.txn_index = i;
    ulong prior_payer = p.accounts[0].lamports;
    fd_runtime_prepare_and_execute_txn( mini->runtime, bank, &in, &out );
    if( !out.err.is_committable || (!!out.err.txn_err)!=(i==FAILED) )
      FD_LOG_ERR(( "txn %lu committable %d error %d instruction error %d", i, out.err.is_committable, out.err.txn_err, out.err.exec_err ));
    fd_runtime_commit_txn( mini->runtime, bank, &in, &out );
    FD_TEST( out.err.is_committable );
    if( !verify ) continue;
    FD_TEST( p.seen==(i==FAILED ? 1U : 3U) );
    if( i==FAILED ) FD_TEST( prior_payer-p.accounts[0].lamports==5000UL );
    if( i<2 ) FD_TEST( p.accounts[1].lamports==(i ? 1000002001UL : 1000001000UL) );
    if( i==3 ) FD_TEST( p.accounts[1].data[BUFFER_METADATA_SIZE]==3 && p.accounts[1].data[BUFFER_METADATA_SIZE+200]==3 );
    if( i==TXNS-2 ) FD_TEST( !p.accounts[1].lamports );
    if( i==TXNS-1 ) FD_TEST( p.accounts[1].lamports==2000000UL && !p.accounts[1].size );
    check_account( mini, bank, p.accounts );
    check_account( mini, bank, p.accounts+1 );
  }
  long elapsed = fd_log_wallclock()-start;
  *cpu_ns += thread_ns()-start_cpu;
  if( enabled==2 ) {
    FD_TEST( fd_diff_capture );
    fd_diff_shadow_bank( FD_SHADOW_COMPLETE, bank, 0UL, NULL );
  }
  fd_diff_capture = NULL;
  if( verify ) {
    FD_TEST( p.counts[FD_DIFF_FULL]==4 && p.counts[FD_DIFF_PATCH]==TXNS-6 && p.counts[FD_DIFF_DELETE]==1 );
    FD_TEST( p.sequence==2*TXNS-1 );
    printf( "verified %lu writes in one slot: %lu full, %lu patch, %lu metadata, %lu delete\n",
            p.sequence, p.counts[FD_DIFF_FULL], p.counts[FD_DIFF_PATCH], p.counts[FD_DIFF_META], p.counts[FD_DIFF_DELETE] );
    printf( "patch subset: %lu v1 frame bytes, %lu raw post-image bytes\n", p.patch_wire_bytes, p.patched_image_bytes );
  }
  return elapsed;
}

int
main( int argc, char ** argv ) {
  int pairs = fd_env_strip_cmdline_int( &argc, &argv, "--bench-pairs", "FD_DIFF_BENCH_PAIRS", 16 );
  FD_TEST( pairs>0 && pairs<=INT_MAX/TXNS );
  fd_svm_mini_limits_t limits[1];
  fd_svm_mini_t * mini = fd_svm_test_boot( &argc, &argv, fd_svm_mini_limits_default( limits ) );
  long warm = 0, total[2] = {0}, cpu[2] = {0};
  replay( mini, 1, 1, &warm );
  if( getenv( "FD_DIFF_SHADOW_JOURNAL" ) ) {
    warm = 0L;
    replay( mini, 2, 0, &warm );
    printf( "native shadow capture: %.0f thread CPU ns/txn\n", (double)warm/TXNS );
    fd_svm_test_halt( mini );
    return 0;
  }
  for( int j=0; j<pairs; j++ ) {
    total[j%2] += replay( mini, j%2, 0, cpu+j%2 );
    total[1-j%2] += replay( mini, 1-j%2, 0, cpu+(1-j%2) );
  }
  printf( "signed fixture, execution + commit ns/txn: capture off %.0f, on %.0f (%d txns/mode)\n",
          (double)total[0]/(pairs*TXNS), (double)total[1]/(pairs*TXNS), pairs*TXNS );
  printf( "thread CPU ns/txn: capture off %.0f, on %.0f\n", (double)cpu[0]/(pairs*TXNS), (double)cpu[1]/(pairs*TXNS) );
  fd_svm_test_halt( mini );
  return 0;
}
