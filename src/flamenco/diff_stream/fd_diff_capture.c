#include "fd_diff_capture.h"

__thread struct fd_diff_capture * fd_diff_capture;

static void
select_payload( struct fd_diff_capture * cap, struct fd_diff_write * w, fd_acc_t const * acc ) {
  if( !acc->lamports ) { w->kind = FD_DIFF_DELETE; return; }
  w->kind    = FD_DIFF_FULL;
  w->full    = acc->data;
  w->full_sz = acc->data_len;
  if( !w->base_version || !acc->prior_data || !acc->prior_lamports ||
      memcmp( acc->owner, acc->prior_owner, 32 ) ) return;

  ulong bytes = 10UL+66UL; /* v1 frame and one batch header */
  ulong max_runs = acc->data_len>bytes ? (acc->data_len-bytes)/8UL : 0UL;
  int n = fd_diff_changes( acc->prior_data, acc->prior_data_len, acc->data, acc->data_len,
                           cap->runs, fd_ulong_min( cap->run_cap, max_runs ) );
  if( n<0 ) return;
  for( int j=0; j<n; j++ ) bytes += 8UL + cap->runs[j].length;
  /* The Go v1 reader requires a byte after the final run header. */
  if( n && (bytes>=acc->data_len || !cap->runs[n-1].length) ) return;
  w->full = NULL;
  w->full_sz = 0UL;
  w->kind = n ? FD_DIFF_PATCH : FD_DIFF_META;
  w->batch.updates = cap->runs;
  w->batch.update_cnt = (ulong)n;
}

void
fd_diff_capture_account( fd_bank_t const * bank, uchar const key[32], fd_acc_t const * acc,
                         ulong txn_index, int is_block_write ) {
  struct fd_diff_capture * cap = fd_diff_capture;
  struct fd_diff_write w = { .slot=bank->f.slot, .bank_seq=bank->bank_seq, .txn_index=txn_index,
                             .lamports=acc->lamports, .executable=!!acc->executable, .is_block_write=is_block_write };
  memcpy( w.batch.account, key, 32 );
  memcpy( w.batch.program, acc->lamports ? acc->owner : acc->prior_owner, 32 );
  w.base_version  = cap->base( cap->ctx, w.bank_seq, key, acc );
  w.write_version = FD_ATOMIC_FETCH_AND_ADD( cap->sequence, 1UL ) + 1UL;
  select_payload( cap, &w, acc );
  cap->emit( cap->ctx, &w );
}

void
fd_diff_capture_txn( fd_bank_t const * bank, fd_txn_out_t const * out, ulong txn_index ) {
  if( !out->err.is_committable || out->err.is_noop ) return;
  for( ushort i=0; i<out->accounts.cnt; i++ ) {
    if( !out->accounts.is_writable[i] || !out->accounts.account_acquired[i] ) continue;
    if( out->err.txn_err ? (i!=0 && i!=out->accounts.nonce_idx_in_txn) : !out->accounts.touched[i] ) continue;
    fd_acc_t const * acc = out->accounts.account[i];
    if( !acc->commit ) continue;
    fd_diff_capture_account( bank, out->accounts.keys[i].uc, acc, txn_index, 0 );
    if( FD_UNLIKELY( !fd_diff_capture ) ) return;
  }
}
