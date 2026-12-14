#ifndef HEADER_fd_src_flamenco_diff_stream_fd_diff_stream_h
#define HEADER_fd_src_flamenco_diff_stream_fd_diff_stream_h

#include <stddef.h>
#include <stdint.h>

#define FD_DIFF_VERSION 1U

typedef struct fd_diff_update {
  uint32_t offset;
  uint32_t length;  /* Zero truncates to offset. */
  uint8_t const * data;
} fd_diff_update_t;

typedef struct fd_diff_batch {
  uint8_t account[32];
  uint8_t program[32];
  size_t update_cnt;  /* Zero encodes account deletion. */
  fd_diff_update_t const * updates;
} fd_diff_batch_t;

typedef struct fd_diff {
  uint64_t slot;
  size_t batch_cnt;
  fd_diff_batch_t const * batches;
} fd_diff_t;

/* Returns run count, or -1 on capacity/format limits. Runs borrow new_data.
   An unchanged image yields zero runs. Omit that batch to avoid encoding a delete. */
int fd_diff_changes( uint8_t const * old_data, size_t old_sz,
                     uint8_t const * new_data, size_t new_sz,
                     fd_diff_update_t * runs, size_t run_cap );

/* Returns bytes written, or zero on error. Discard partial output on error. */
size_t fd_diff_encode( fd_diff_t const * diff, uint8_t * out, size_t cap );

/* Decode one complete frame. Views borrow the wire and caller's scratch.
   Returns 0 on success, -1 on error. On error, discard scratch. */
int fd_diff_decode( uint8_t const * wire, size_t sz, fd_diff_t * diff,
                    fd_diff_batch_t * batches, size_t batch_cap,
                    fd_diff_update_t * runs, size_t run_cap );

/* Apply a decoded batch in place. Data and run payloads must not overlap.
   Returns 0 on success, -1 on insufficient space or invalid input. */
int fd_diff_apply( fd_diff_batch_t const * batch, uint8_t * data, size_t * sz, size_t cap );

#endif
