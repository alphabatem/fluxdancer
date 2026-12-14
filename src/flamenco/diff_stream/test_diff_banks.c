#define _GNU_SOURCE
#include "../../discof/execrp/fd_execrp_tile.c"
#include "../runtime/tests/fd_solfuzz_private.h"
#include "../runtime/tests/generated/block.pb.h"
#include "fd_diff_shadow.h"
#include <stdio.h>
#include <stdlib.h>
#include <sys/mman.h>

struct account {
  uchar key[32], owner[32];
  ulong version, checked, lamports, size, index;
  uchar * data;
  int executable;
};

struct bank_stats {
  ulong slot, bank_seq, txns, writes, kind[4], raw_bytes, body_bytes;
  ulong count, sequence, seeds, block_writes, full_without_base;
  long elapsed_ns;
  struct account * accounts;
};

static struct bank_stats stats;
static fd_execrp_tile_t tile;
static fd_execrp_txn_exec_msg_t * request;
static fd_execrp_task_done_msg_t * response;
static uchar metrics[ FD_METRICS_FOOTPRINT(0) ] __attribute__((aligned(FD_METRICS_ALIGN)));
static fd_diff_update_t runs[128];
static struct fd_diff_capture * observer;
static struct fd_diff_capture * shadow;
static fd_bank_t * bank;

static struct account *
account( uchar const key[32] ) {
  for( ulong i=0; i<stats.count; i++ )
    if( !memcmp( stats.accounts[i].key, key, 32 ) ) return stats.accounts+i;
  stats.accounts = realloc( stats.accounts, (stats.count+1UL)*sizeof(struct account) );
  FD_TEST( stats.accounts );
  struct account * a = stats.accounts+stats.count++;
  *a = (struct account){ .index=ULONG_MAX };
  memcpy( a->key, key, 32 );
  return a;
}

static ulong
base( void * ctx FD_PARAM_UNUSED, ulong bank_seq, uchar const key[32], fd_acc_t const * acc ) {
  FD_TEST( bank_seq==stats.bank_seq );
  struct account const * a = account( key );
  if( !a->version || !a->lamports || !acc->prior_data ) return 0;
  if( a->lamports!=acc->prior_lamports || a->executable!=!!acc->prior_executable ||
      a->size!=acc->prior_data_len || memcmp( a->owner, acc->prior_owner, 32 ) ) return 0;
  return !a->size || !memcmp( a->data, acc->prior_data, a->size ) ? a->version : 0;
}

static void
receive( void * ctx FD_PARAM_UNUSED, struct fd_diff_write const * w ) {
  struct account * a = account( w->batch.account );
  FD_TEST( w->slot==stats.slot && w->bank_seq==stats.bank_seq );
  FD_TEST( w->txn_index==(w->is_block_write ? ULONG_MAX : stats.txns) );
  FD_TEST( w->write_version==stats.seeds+stats.writes+1UL && a->version==a->checked );
  a->index = w->txn_index;
  if( w->kind==FD_DIFF_PATCH || w->kind==FD_DIFF_META ) FD_TEST( w->base_version && w->base_version==a->version );
  a->version = w->write_version;
  a->lamports = w->lamports;
  a->executable = w->executable;
  memcpy( a->owner, w->batch.program, 32 );
  stats.writes++;
  stats.block_writes += (ulong)w->is_block_write;
  stats.kind[w->kind]++;
  if( w->kind==FD_DIFF_FULL ) {
    stats.full_without_base += !w->base_version;
    free( a->data );
    a->data = w->full_sz ? malloc( w->full_sz ) : NULL;
    if( w->full_sz ) { FD_TEST( a->data ); memcpy( a->data, w->full, w->full_sz ); }
    a->size = w->full_sz;
    stats.body_bytes += w->full_sz;
    return;
  }
  if( w->kind==FD_DIFF_META ) return;
  ulong cap = a->size, wire_sz = 76UL;
  for( ulong i=0; i<w->batch.update_cnt; i++ ) {
    fd_diff_update_t const * r = w->batch.updates+i;
    cap = fd_ulong_max( cap, (ulong)r->offset+r->length );
    wire_sz += 8UL+r->length;
  }
  uchar * wire = malloc( wire_sz );
  FD_TEST( wire );
  fd_diff_t frame = { w->slot, 1, &w->batch };
  FD_TEST( fd_diff_encode( &frame, wire, wire_sz )==wire_sz );
  fd_diff_batch_t batch;
  fd_diff_update_t decoded[128];
  FD_TEST( !fd_diff_decode( wire, wire_sz, &frame, &batch, 1, decoded, 128 ) );
  FD_TEST( frame.slot==w->slot && !memcmp( a->key, batch.account, 32 ) && !memcmp( a->owner, batch.program, 32 ) );
  if( cap>a->size ) { a->data = realloc( a->data, cap ); FD_TEST( a->data ); }
  FD_TEST( !fd_diff_apply( &batch, a->data, &a->size, cap ) );
  stats.body_bytes += wire_sz;
  free( wire );
}

static void
check_stored( fd_accdb_t * db, struct account * a ) {
  FD_TEST( a->checked<a->version );
  fd_acc_t ro = fd_accdb_read_one( db, bank->accdb_fork_id, a->key );
  FD_TEST( ro.lamports==a->lamports && ro.data_len==a->size );
  FD_TEST( !ro.lamports || (!memcmp( ro.owner, a->owner, 32 ) && !!ro.executable==a->executable) );
  FD_TEST( !ro.data_len || !memcmp( ro.data, a->data, a->size ) );
  stats.raw_bytes += ro.data_len;
  fd_accdb_unread_one( db, &ro );
  a->checked = a->version;
}

void __real_fd_accdb_unwrite_one( fd_accdb_t *, fd_acc_t * );
void __wrap_fd_accdb_unwrite_one( fd_accdb_t *, fd_acc_t * );

void
__wrap_fd_accdb_unwrite_one( fd_accdb_t * db, fd_acc_t * acc ) {
  struct account * a = NULL;
  if( fd_diff_capture && fd_diff_capture!=shadow && acc->commit ) {
    a = account( acc->pubkey );
    FD_TEST( a->index==ULONG_MAX && a->version>a->checked );
  }
  __real_fd_accdb_unwrite_one( db, acc );
  if( a ) check_stored( db, a );
}

void __real_fd_accdb_release_ab( fd_accdb_t *, ulong, fd_acc_t *, ulong, fd_acc_t * );
void __wrap_fd_accdb_release_ab( fd_accdb_t *, ulong, fd_acc_t *, ulong, fd_acc_t * );

void
__wrap_fd_accdb_release_ab( fd_accdb_t * db, ulong cnt, fd_acc_t * accs, ulong exec_cnt, fd_acc_t * execs ) {
  if( !fd_diff_capture || fd_diff_capture==shadow ) { __real_fd_accdb_release_ab( db, cnt, accs, exec_cnt, execs ); return; }
  ulong committed = 0;
  for( ulong i=0; i<cnt; i++ ) {
    if( !accs[i]._writable || !accs[i].commit ) continue;
    struct account const * a = account( accs[i].pubkey );
    FD_TEST( a->index==stats.txns && a->version>a->checked );
    committed++;
  }
  __real_fd_accdb_release_ab( db, cnt, accs, exec_cnt, execs );
  ulong checked = 0;
  for( ulong i=0; i<stats.count; i++ ) {
    struct account * a = stats.accounts+i;
    if( a->version==a->checked ) continue;
    check_stored( db, a );
    checked++;
  }
  FD_TEST( checked==committed );
}

static int
dispatch( fd_solfuzz_runner_t * runner, fd_txn_p_t const * tx, ulong index ) {
  if( !index ) {
    tile.banks = runner->banks;
    tile.runtime->sysvar_bank_seq = 0UL;
    tile.runtime->accdb = runner->accdb;
#ifdef HEADER_fd_src_flamenco_runtime_fd_bpf_frames_h
    tile.runtime->bpf_frames = runner->runtime->bpf_frames;
#endif
    tile.runtime->progcache = runner->progcache;
    tile.runtime->status_cache = NULL;
    tile.runtime->log.log_collector = &tile.log_collector;
    tile.runtime->fuzz.enabled = tile.runtime->fuzz.reclaim_accounts = 1;
  }
  FD_TEST( stats.txns==index );
  request->bank_idx = runner->bank->idx;
  request->txn_idx = request->index_in_slot = index;
  *request->txn = *tx;
  static fd_frag_meta_t ring[FD_MCACHE_BLOCK];
  fd_frag_meta_t * cache = ring;
  ulong seq=index, depth=FD_MCACHE_BLOCK, credit=0, *credit_ptr=&credit;
  int reliable=0;
  fd_stem_context_t stem = { .mcaches=&cache, .seqs=&seq, .depths=&depth, .out_reliable=&reliable, .in_fseq=&credit_ptr };
  ulong sig = FD_EXECRP_TT_TXN_EXEC<<32;
  FD_TEST( !returnable_frag( &tile, 0, index, sig, tile.replay_in->chunk0, sizeof(*request), 0, 0, 0, &stem ) );
  fd_frag_meta_t const * m = ring+fd_mcache_line_idx( index, depth );
  FD_TEST( seq==index+1 && credit==seq && fd_frag_meta_seq_query(m)==index && m->sig==sig );
  FD_TEST( response->bank_idx==request->bank_idx && response->txn_exec->txn_idx==index );
  stats.txns++;
  return response->txn_exec->is_committable;
}

static void
block_phase( fd_solfuzz_runner_t * runner, int entering ) {
  bank = runner->bank;
  if( entering ) {
    /* Fixture accounts seed the parent. Execute writes on its child, as replay does. */
    bank->parent_accdb_fork_id = bank->accdb_fork_id;
    bank->accdb_fork_id = fd_accdb_attach_child( runner->accdb, bank->parent_accdb_fork_id );
  }
  stats.bank_seq = bank->bank_seq;
  fd_diff_capture = observer;
  if( shadow && observer==shadow )
    fd_diff_shadow_bank( entering ? FD_SHADOW_BEGIN : FD_SHADOW_COMPLETE, bank, 0UL, NULL );
  if( !entering ) fd_diff_capture = NULL;
  stats.elapsed_ns += entering ? -fd_log_wallclock() : fd_log_wallclock();
}

static void
seed_accounts( fd_exec_test_block_context_t const * input ) {
  for( ulong i=0; i<input->acct_states_count; i++ ) {
    fd_exec_test_acct_state_t const * src = input->acct_states+i;
    if( !src->lamports || src->which_data_repr==FD_EXEC_TEST_ACCT_STATE_DATA_HASH_TAG ) continue;
    struct account * a = account( src->address );
    FD_TEST( !a->version );
    a->version = a->checked = ++stats.sequence;
    a->lamports = src->lamports;
    a->executable = src->executable;
    memcpy( a->owner, src->owner, 32 );
    if( !src->data_repr.data || !src->data_repr.data->size ) continue;
    a->size = src->data_repr.data->size;
    a->data = malloc( a->size );
    FD_TEST( a->data );
    memcpy( a->data, src->data_repr.data->bytes, a->size );
  }
  stats.seeds = stats.sequence;
}

static void
run_bank( fd_solfuzz_runner_t * runner, char const * path ) {
  FILE * file = fopen( path, "rb" );
  FD_TEST( file && !fseek( file, 0, SEEK_END ) );
  long sz = ftell( file );
  FD_TEST( sz>0 && !fseek( file, 0, SEEK_SET ) );
  uchar * buf = malloc( (ulong)sz );
  FD_TEST( buf && fread( buf, 1, (ulong)sz, file )==(ulong)sz );
  fclose( file );
  fd_exec_test_block_fixture_t fixture = {0};
#ifdef PB_PROTO_HEADER_VERSION
  FD_TEST( sol_compat_decode_lenient( &fixture, buf, (ulong)sz, &fd_exec_test_block_fixture_t_msg ) );
#else
  fd_spad_push( runner->spad );
  FD_TEST( fd_pb_decode( &fd_exec_test_block_fixture_desc, &fixture, buf, (ulong)sz, runner->spad ) );
#endif
  FD_TEST( fixture.has_input && fixture.input.has_bank && fixture.has_output && !fixture.output.has_error );
  struct fd_diff_capture cap = { NULL, &stats.sequence, base, receive, runs, 128, NULL, NULL };
  long off_ns = 0;
  for( int mode=0; mode<3+!!shadow; mode++ ) {
    stats = (struct bank_stats){ .slot=fixture.input.bank.slot };
    observer = mode ? &cap : NULL;
    if( mode==3 ) observer=shadow;
    if( mode==2 ) seed_accounts( &fixture.input );
    fd_spad_push( runner->spad );
    void * output = NULL;
    fd_solfuzz_pb_execute_wrapper( runner, &fixture.input, &output, fd_solfuzz_pb_block_run );
    fd_accdb_purge( runner->accdb, bank->parent_accdb_fork_id );
    fd_exec_test_block_effects_t const * actual = output;
    FD_TEST( actual && !actual->has_error && actual->slot_capitalization==fixture.output.slot_capitalization );
    FD_TEST( !memcmp( actual->bank_hash, fixture.output.bank_hash, 32 ) );
    FD_TEST( stats.txns==fixture.input.txns_count );
    fd_spad_pop( runner->spad );
    if( !mode ) off_ns = stats.elapsed_ns;
    else if( mode<3 ) printf( "%s slot=%lu base=%s txns=%lu writes=%lu block_writes=%lu full=%lu unknown=%lu patch=%lu meta=%lu delete=%lu raw=%lu body=%lu off_ns=%ld verify_ns=%ld\n",
                       path, stats.slot, mode==2 ? "shared" : "cold", stats.txns, stats.writes, stats.block_writes,
                       stats.kind[FD_DIFF_FULL], stats.full_without_base, stats.kind[FD_DIFF_PATCH], stats.kind[FD_DIFF_META],
                       stats.kind[FD_DIFF_DELETE], stats.raw_bytes, stats.body_bytes, off_ns, stats.elapsed_ns );
    for( ulong i=0; i<stats.count; i++ ) {
      FD_TEST( stats.accounts[i].checked==stats.accounts[i].version );
      free( stats.accounts[i].data );
    }
    free( stats.accounts );
  }
  observer = NULL;
#ifdef PB_PROTO_HEADER_VERSION
  pb_release( &fd_exec_test_block_fixture_t_msg, &fixture );
#else
  fd_spad_pop( runner->spad );
#endif
  free( buf );
}

int
main( int argc, char ** argv ) {
  fd_boot( &argc, &argv );
  FD_TEST( argc>1 );
  char const * journal=getenv( "FD_DIFF_SHADOW_JOURNAL" );
  if( journal ) {
    FD_TEST( argc==2 && !fd_diff_shadow_join( journal, 1UL, 2UL ) );
    shadow=fd_diff_capture;
    fd_diff_capture=NULL;
  }
  ulong part_max = fd_wksp_part_max_est( 22UL<<30, 64UL<<10 );
  ulong data_max = fd_wksp_data_max_est( 22UL<<30, part_max );
  fd_wksp_t * wksp = fd_wksp_demand_paged_new( "diff-banks", 42U, part_max, data_max );
  FD_TEST( wksp );
  FD_TEST( !madvise( wksp, fd_wksp_footprint( part_max, data_max ), MADV_NOHUGEPAGE ) );
  request  = fd_wksp_alloc_laddr( wksp, 128UL, sizeof(*request), 1UL );
  response = fd_wksp_alloc_laddr( wksp, 128UL, sizeof(*response), 1UL );
  FD_TEST( request && response );
  *request = (fd_execrp_txn_exec_msg_t){0};
  tile.replay_in->mem = tile.execrp_replay_out->mem = wksp;
  tile.replay_in->chunk0 = tile.replay_in->wmark = fd_laddr_to_chunk( wksp, request );
  tile.execrp_replay_out->chunk = tile.execrp_replay_out->chunk0 = tile.execrp_replay_out->wmark = fd_laddr_to_chunk( wksp, response );
  fd_solfuzz_runner_options_t opts = { .single_txn_bank_test=1 };
  fd_solfuzz_runner_t * runner = fd_solfuzz_runner_new( wksp, 3, &opts );
  FD_TEST( runner );
  runner->block_txn = dispatch;
  runner->block_phase = block_phase;
  fd_metrics_register( (ulong *)fd_metrics_new( metrics, 0 ) );
  for( int i=1; i<argc; i++ ) run_bank( runner, argv[i] );
  fd_solfuzz_runner_delete( runner );
  fd_wksp_delete_anonymous( wksp );
  fd_halt();
  return 0;
}
