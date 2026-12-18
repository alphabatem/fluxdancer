#ifndef HEADER_fd_src_flamenco_diff_stream_fd_diff_capture_h
#define HEADER_fd_src_flamenco_diff_stream_fd_diff_capture_h

#include "fd_diff_stream.h"
#include "../runtime/fd_runtime.h"

#define FD_DIFF_PREIMAGE_BASE ULONG_MAX

enum fd_diff_kind { FD_DIFF_FULL, FD_DIFF_PATCH, FD_DIFF_META, FD_DIFF_DELETE };

struct fd_diff_write {
  enum fd_diff_kind kind;
  fd_accdb_t * db;
  ulong slot, bank_seq, txn_index, write_version, base_version;
  ulong lamports;
  int executable, is_block_write;
  fd_diff_batch_t batch;  /* Runs are valid for PATCH only. */
  uchar const * full;
  ulong full_sz;
};

/* One registration per replay lane. Callbacks borrow data until emit returns.
   base returns zero for a full image, a verified version, or FD_DIFF_PREIMAGE_BASE for a digest. */
struct fd_diff_capture {
  void * ctx;
  ulong * sequence;  /* Shared by participating lanes, initially zero. */
  ulong (*base)( void *, ulong bank_seq, uchar const key[32], fd_acc_t const * acc );
  void  (*emit)( void *, struct fd_diff_write const * );
  fd_diff_update_t * runs;
  ulong run_cap;
  void (*txn)( void *, fd_runtime_t *, fd_bank_t const *, fd_txn_in_t const *, fd_txn_out_t const * );
  uchar * parent_data; /* Optional slot-end buffer for same-bank rewrites. */
};

extern __thread struct fd_diff_capture * fd_diff_capture;

void fd_diff_capture_txn( fd_bank_t const * bank, fd_runtime_t * rt, fd_txn_out_t const * out, ulong txn_index );
/* Returns unchanged chunks relative to the acquired line, zero for a full copy. */
uint fd_diff_capture_account( fd_bank_t const * bank, fd_accdb_t * db, uchar const key[32], fd_acc_t const * acc,
                              ulong txn_index, int is_block_write );

#endif
