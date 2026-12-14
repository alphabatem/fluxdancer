#ifndef HEADER_fd_src_flamenco_diff_stream_fd_diff_shadow_h
#define HEADER_fd_src_flamenco_diff_stream_fd_diff_shadow_h

#include "fd_diff_capture.h"

enum { FD_SHADOW_BEGIN=4, FD_SHADOW_COMPLETE, FD_SHADOW_DEAD, FD_SHADOW_ROOT, FD_SHADOW_BASELINE, FD_SHADOW_TXN };

int fd_diff_shadow_join( char const * path, ulong lane, ulong lanes );
void fd_diff_shadow_bank( uint kind, fd_bank_t const * bank, ulong parent, uchar const * hash );

#endif
