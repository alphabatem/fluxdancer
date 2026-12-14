#ifndef HEADER_fd_src_flamenco_diff_stream_fd_diff_shadow_h
#define HEADER_fd_src_flamenco_diff_stream_fd_diff_shadow_h

#include "fd_diff_capture.h"

enum { FD_SHADOW_BEGIN=4, FD_SHADOW_COMPLETE, FD_SHADOW_DEAD, FD_SHADOW_ROOT, FD_SHADOW_BASELINE, FD_SHADOW_TXN,
       FD_SHADOW_BLOCK, FD_SHADOW_SLOT, FD_SHADOW_REWARD };
enum { FD_SHADOW_FEE=1, FD_SHADOW_STAKING, FD_SHADOW_VOTING };

int  fd_diff_shadow_feed( void );
void fd_diff_shadow_slot( ulong slot );
void fd_diff_shadow_block( fd_bank_t const * bank, uchar const * hash, uchar const * parent_hash, long timestamp );
void fd_diff_shadow_reward( fd_bank_t const * bank, fd_acc_t const * acc, uint kind, ulong amount );

int fd_diff_shadow_join( char const * path, ulong lane, ulong lanes );
void fd_diff_shadow_bank( uint kind, fd_bank_t const * bank, ulong parent, uchar const * hash );

#endif
