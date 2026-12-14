#ifndef HEADER_fd_src_flamenco_diff_stream_fd_diff_txn_h
#define HEADER_fd_src_flamenco_diff_stream_fd_diff_txn_h

#include "../runtime/fd_runtime.h"

#define FD_DIFF_TXN_MAX (1UL<<20)

ulong fd_diff_txn_encode( uchar * dst, ulong cap, fd_runtime_t * rt, fd_bank_t const * bank,
                          fd_txn_in_t const * in, fd_txn_out_t const * out );

#endif
