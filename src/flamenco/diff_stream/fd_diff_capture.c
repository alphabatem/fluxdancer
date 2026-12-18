#include "fd_diff_capture.h"

__thread struct fd_diff_capture * fd_diff_capture;

static void
select_payload( struct fd_diff_capture * cap, struct fd_diff_write * w, fd_acc_t const * acc ) {
  if( !acc->lamports ) { w->kind = FD_DIFF_DELETE; return; }
  w->kind    = FD_DIFF_FULL;
  w->full    = acc->data;
  w->full_sz = acc->data_len;
  if( !w->base_version || !acc->prior_lamports || (!acc->prior_data && acc->prior_data_len) ) return;
  if( w->base_version!=FD_DIFF_PREIMAGE_BASE && memcmp( acc->owner, acc->prior_owner, 32 ) ) return;

  ulong bytes = 10UL+66UL + (w->base_version==FD_DIFF_PREIMAGE_BASE ? 32UL : 0UL); /* v1 frame and one batch header */
  ulong max_runs = acc->data_len>bytes ? (acc->data_len-bytes)/8UL : 0UL;
  int n = fd_diff_changes( acc->prior_data, acc->prior_data_len, acc->data, acc->data_len,
                           cap->runs, fd_ulong_min( cap->run_cap, max_runs ) );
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

uint
fd_diff_capture_account( fd_bank_t const * bank, fd_accdb_t * db, uchar const key[32], fd_acc_t const * acc,
                         ulong txn_index, int is_block_write ) {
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
  select_payload( cap, &w, acc );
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

void
fd_diff_capture_txn( fd_bank_t const * bank, fd_accdb_t * db, fd_txn_out_t const * out, ulong txn_index ) {
  if( !out->err.is_committable || out->err.is_noop ) return;
  for( ushort i=0; i<out->accounts.cnt; i++ ) {
    if( !out->accounts.is_writable[i] || !out->accounts.account_acquired[i] ) continue;
    if( out->err.txn_err ? (i!=0 && i!=out->accounts.nonce_idx_in_txn) : !out->accounts.touched[i] ) continue;
    fd_acc_t * acc = out->accounts.account[i];
    if( !acc->commit ) continue;
    uint clean = fd_diff_capture_account( bank, db, out->accounts.keys[i].uc, acc, txn_index, 0 );
    acc->_clean_chunks = out->accounts.is_bundle ? 0U : clean;
    if( FD_UNLIKELY( !fd_diff_capture ) ) return;
  }
}
