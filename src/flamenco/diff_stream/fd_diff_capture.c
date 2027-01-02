#include "fd_diff_capture.h"
#include "../runtime/fd_system_ids.h"
#include "../runtime/program/fd_bpf_loader_program.h"

__thread struct fd_diff_capture * fd_diff_capture;

/* Only a single direct loader write and compute budget instructions. */
static ulong
loader_range( fd_runtime_t const * rt, fd_txn_out_t const * out, ushort idx, ulong * off ) {
  fd_acc_t const * acc = out->accounts.account[idx];
  if( out->err.txn_err || out->accounts.is_bundle || acc->prior_data_len!=acc->data_len ) return 0UL;
  if( memcmp( acc->owner, fd_solana_bpf_loader_upgradeable_program_id.uc, 32 ) ) return 0UL;
  fd_instr_info_t const * write = NULL;
  for( ulong i=0; i<rt->instr.trace_length; i++ ) {
    fd_instr_info_t const * ix = rt->instr.trace+i;
    if( ix->stack_height!=1 ) return 0UL;
    fd_pubkey_t const * program = &out->accounts.keys[ix->program_id];
    if( fd_pubkey_eq( program, &fd_solana_compute_budget_program_id ) ) continue;
    if( write || !fd_pubkey_eq( program, &fd_solana_bpf_loader_upgradeable_program_id ) ) return 0UL;
    write = ix;
  }
  if( !write || !write->acct_cnt || write->accounts[0].index_in_transaction!=idx ) return 0UL;
  fd_bpf_instruction_t ix = {0};
  if( fd_bpf_instruction_decode( &ix, write->data, write->data_sz, 1 ) || ix.discriminant!=FD_BPF_INSTR_WRITE ) return 0UL;
  ulong start = BUFFER_METADATA_SIZE + (ulong)ix.inner.write.offset;
  if( start+ix.inner.write.bytes_len>acc->data_len ) return 0UL;
  *off = start;
  return ix.inner.write.bytes_len;
}

static void
select_payload( struct fd_diff_capture * cap, struct fd_diff_write * w, fd_acc_t const * acc, ulong off, ulong len ) {
  if( !acc->lamports ) { w->kind = FD_DIFF_DELETE; return; }
  w->kind    = FD_DIFF_FULL;
  w->full    = acc->data;
  w->full_sz = acc->data_len;
  if( !w->base_version || !acc->prior_lamports || (!acc->prior_data && acc->prior_data_len) ) return;
  if( w->base_version!=FD_DIFF_PREIMAGE_BASE && memcmp( acc->owner, acc->prior_owner, 32 ) ) return;

  ulong bytes = 10UL+66UL + (w->base_version==FD_DIFF_PREIMAGE_BASE ? 32UL : 0UL); /* v1 frame and one batch header */
  ulong max_runs = acc->data_len>bytes ? (acc->data_len-bytes)/8UL : 0UL;
  ulong limit = fd_ulong_min( cap->run_cap, max_runs );
  int n;
  if( FD_UNLIKELY( len ) ) {
    n = fd_diff_changes( acc->prior_data+off, len, acc->data+off, len, cap->runs, limit );
    for( int j=0; j<n; j++ ) cap->runs[j].offset += (uint)off;
  } else n = fd_diff_changes( acc->prior_data, acc->prior_data_len, acc->data, acc->data_len, cap->runs, limit );
  if( FD_UNLIKELY( n<0 && acc->data_len>=(128UL<<10) && acc->data_len==acc->prior_data_len && limit>=128UL ) ) {
    /* Fragmented writes can still leave most large account pages unchanged. */
    ulong step = fd_ulong_pow2_up( acc->data_len )/128UL;
    ulong selected = 0UL;
    n = 0;
    for( ulong i=0; i<acc->data_len; i+=step ) {
      ulong sz = fd_ulong_min( step, acc->data_len-i );
      if( !memcmp( acc->prior_data+i, acc->data+i, sz ) ) continue;
      if( selected>=acc->data_len/2UL ) return;
      ulong lo=i, hi=i+sz;
      while( hi-lo>512UL && !memcmp( acc->prior_data+lo, acc->data+lo, 512UL ) ) lo += 512UL;
      while( hi-lo>512UL && !memcmp( acc->prior_data+hi-512UL, acc->data+hi-512UL, 512UL ) ) hi -= 512UL;
      selected += hi-lo;
      cap->runs[n++] = (fd_diff_update_t){ (uint)lo, (uint)(hi-lo), acc->data+lo };
    }
  }
  if( n<0 || (!n && w->base_version==FD_DIFF_PREIMAGE_BASE && acc->data_len<=32UL) ) return;
  for( int j=0; j<n; j++ ) bytes += 8UL + cap->runs[j].length;
  /* The Go v1 reader requires a byte after the final run header. */
  if( n && (bytes>=acc->data_len || !cap->runs[n-1].length) ) return;
  w->full = NULL;
  w->full_sz = 0UL;
  w->kind = n ? FD_DIFF_PATCH : FD_DIFF_META;
  w->batch.updates = cap->runs;
  w->batch.update_cnt = (ulong)n;
}

static uint
capture_account( fd_bank_t const * bank, fd_accdb_t * db, uchar const key[32], fd_acc_t const * acc,
                 ulong txn_index, int is_block_write, ulong off, ulong len ) {
  struct fd_diff_capture * cap = fd_diff_capture;
  fd_acc_t from_parent;
  if( cap->parent_data && acc->_overwrite ) {
    from_parent = *acc;
    from_parent.prior_data = cap->parent_data;
    from_parent.prior_data_len = FD_RUNTIME_ACC_SZ_MAX;
    from_parent.prior_lamports = 0UL;
    if( bank->parent_accdb_fork_id.val!=bank->accdb_fork_id.val )
      fd_accdb_read_one_nocache( db, bank->parent_accdb_fork_id, key, &from_parent.prior_lamports,
                                &from_parent.prior_executable, from_parent.prior_owner, cap->parent_data, &from_parent.prior_data_len );
    acc = &from_parent;
  }
  struct fd_diff_write w = { .db=db, .slot=bank->f.slot, .bank_seq=bank->bank_seq, .txn_index=txn_index,
                             .lamports=acc->lamports, .executable=!!acc->executable, .is_block_write=is_block_write };
  memcpy( w.batch.account, key, 32 );
  memcpy( w.batch.program, acc->lamports ? acc->owner : acc->prior_owner, 32 );
  w.base_version  = cap->base( cap->ctx, w.bank_seq, key, acc );
  w.write_version = FD_ATOMIC_FETCH_AND_ADD( cap->sequence, 1UL ) + 1UL;
  select_payload( cap, &w, acc, off, len );
  uint clean = 0U;
  if( FD_UNLIKELY( acc->data_len>=(128UL<<10) &&
                   acc->_overwrite && !cap->parent_data && acc->prior_data_len==acc->data_len &&
                   (w.kind==FD_DIFF_PATCH || w.kind==FD_DIFF_META) ) ) {
    int lg = fd_accdb_copy_lg( acc->data_len );
    int cnt = 1+(int)((acc->data_len-1UL)>>lg);
    clean = fd_uint_mask_lsb( cnt );
    for( ulong i=0; i<w.batch.update_cnt; i++ ) {
      fd_diff_update_t const * run = w.batch.updates+i;
      clean &= ~fd_uint_mask( (int)(run->offset>>lg), (int)((run->offset+run->length-1U)>>lg) );
    }
    if( acc->data_len>(1UL<<20) && 2*fd_uint_popcnt( clean )<cnt ) clean = 0U;
  }
  cap->emit( cap->ctx, &w );
  return clean;
}

uint
fd_diff_capture_account( fd_bank_t const * bank, fd_accdb_t * db, uchar const key[32], fd_acc_t const * acc,
                         ulong txn_index, int is_block_write ) {
  return capture_account( bank, db, key, acc, txn_index, is_block_write, 0UL, 0UL );
}

void
fd_diff_capture_txn( fd_bank_t const * bank, fd_runtime_t * rt, fd_txn_out_t const * out, ulong txn_index ) {
  if( !out->err.is_committable || out->err.is_noop ) return;
  for( ushort i=0; i<out->accounts.cnt; i++ ) {
    if( !out->accounts.is_writable[i] || !out->accounts.account_acquired[i] ) continue;
    if( out->err.txn_err ? (i!=0 && i!=out->accounts.nonce_idx_in_txn) : !out->accounts.touched[i] ) continue;
    fd_acc_t * acc = out->accounts.account[i];
    if( !acc->commit ) continue;
    ulong off = 0UL, len = 0UL;
    if( FD_UNLIKELY( acc->data_len>=(128UL<<10) && !fd_diff_capture->parent_data ) ) len = loader_range( rt, out, i, &off );
    uint clean = capture_account( bank, rt->accdb, out->accounts.keys[i].uc, acc, txn_index, 0, off, len );
    acc->_clean_chunks = out->accounts.is_bundle ? 0U : clean;
    if( FD_UNLIKELY( !fd_diff_capture ) ) return;
  }
}
