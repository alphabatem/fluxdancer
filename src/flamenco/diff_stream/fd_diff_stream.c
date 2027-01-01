#include "fd_diff_stream.h"
#include <string.h>

#if !defined(__BYTE_ORDER__) || __BYTE_ORDER__ != __ORDER_LITTLE_ENDIAN__
#error "Firedancer diff_stream requires a little-endian target"
#endif

static inline int
eight_bytes_differ( uint8_t const * a, uint8_t const * b ) {
  uint64_t x, y;
  memcpy( &x, a, 8 );
  memcpy( &y, b, 8 );
  x ^= y;
  /* A zero byte in the XOR ends the run. */
  return !((x-UINT64_C(0x0101010101010101)) & ~x & UINT64_C(0x8080808080808080));
}

int
fd_diff_changes( uint8_t const * old_data, size_t old_sz,
                 uint8_t const * new_data, size_t new_sz,
                 fd_diff_update_t * runs, size_t run_cap ) {
  if( old_sz>UINT32_MAX || new_sz>UINT32_MAX ) return -1;
  if( run_cap>UINT16_MAX ) run_cap = UINT16_MAX;
  size_t common = old_sz<new_sz ? old_sz : new_sz;
  size_t cnt = 0;
  if( old_sz!=new_sz ) {
    if( !run_cap ) return -1;
    runs[cnt++] = (fd_diff_update_t){ (uint32_t)common, (uint32_t)(new_sz-common),
                                     new_sz>common ? new_data+common : NULL };
  }
  size_t i = 0;
  while( i<common ) {
    if( common-i>=32 && !memcmp( old_data+i, new_data+i, 8 ) ) {
      while( common-i>=8192 && cnt<16 && !memcmp( old_data+i, new_data+i, 1024 ) ) i += 1024;
      while( common-i>=256 && !memcmp( old_data+i, new_data+i, 256 ) ) i += 256;
      while( common-i>=32 && !memcmp( old_data+i, new_data+i, 32 ) ) i += 32;
    }
    while( common-i>=8 && !memcmp( old_data+i, new_data+i, 8 ) ) i += 8;
    while( i<common && old_data[i]==new_data[i] ) i++;
    if( i==common ) break;
    if( cnt==run_cap ) return -1;
    size_t start = i++;
    while( i<common && old_data[i]!=new_data[i] ) {
      i++;
      while( common-i>=8 && eight_bytes_differ( old_data+i, new_data+i ) ) i += 8;
    }
    runs[cnt++] = (fd_diff_update_t){ (uint32_t)start, (uint32_t)(i-start), new_data+start };
  }
  return (int)cnt;
}

size_t
fd_diff_encode( fd_diff_t const * diff, uint8_t * out, size_t cap ) {
  size_t pos = 10;
  if( diff->batch_cnt>UINT8_MAX || pos>cap ) return 0;
  out[0] = FD_DIFF_VERSION;
  memcpy( out+1, &diff->slot, 8 );
  out[9] = (uint8_t)diff->batch_cnt;
  for( size_t i=0; i<diff->batch_cnt; i++ ) {
    fd_diff_batch_t const * batch = diff->batches+i;
    if( batch->update_cnt>UINT16_MAX || cap-pos<66 ) return 0;
    uint16_t cnt = (uint16_t)batch->update_cnt;
    memcpy( out+pos,    batch->account, 32 );
    memcpy( out+pos+32, batch->program, 32 );
    memcpy( out+pos+64, &cnt, 2 );
    pos += 66;
    for( size_t j=0; j<cnt; j++ ) {
      fd_diff_update_t const * run = batch->updates+j;
      if( cap-pos<8 || run->length>cap-pos-8 || (run->length && !run->data) ) return 0;
      memcpy( out+pos,   &run->offset, 4 );
      memcpy( out+pos+4, &run->length, 4 );
      pos += 8;
      if( run->length ) memcpy( out+pos, run->data, run->length );
      pos += run->length;
    }
  }
  return pos;
}

int
fd_diff_decode( uint8_t const * wire, size_t sz, fd_diff_t * diff,
                fd_diff_batch_t * batches, size_t batch_cap,
                fd_diff_update_t * runs, size_t run_cap ) {
  size_t pos = 10;
  if( sz<pos || wire[0]!=FD_DIFF_VERSION ) return -1;
  size_t batch_cnt = wire[9];
  if( batch_cnt>batch_cap ) return -1;
  for( size_t i=0; i<batch_cnt; i++ ) {
    if( sz-pos<66 ) return -1;
    uint16_t cnt;
    memcpy( &cnt, wire+pos+64, 2 );
    if( cnt>run_cap ) return -1;
    fd_diff_batch_t * batch = batches+i;
    memcpy( batch->account, wire+pos,    32 );
    memcpy( batch->program, wire+pos+32, 32 );
    batch->update_cnt = cnt;
    batch->updates = cnt ? runs : NULL;
    pos += 66;
    for( size_t j=0; j<cnt; j++ ) {
      if( sz-pos<8 ) return -1;
      memcpy( &runs->offset, wire+pos,   4 );
      memcpy( &runs->length, wire+pos+4, 4 );
      pos += 8;
      if( runs->length>sz-pos ) return -1;
      runs->data = runs->length ? wire+pos : NULL;
      pos += runs->length;
      runs++;
    }
    run_cap -= cnt;
  }
  if( pos!=sz ) return -1;
  memcpy( &diff->slot, wire+1, 8 );
  diff->batch_cnt = batch_cnt;
  diff->batches = batches;
  return 0;
}

int
fd_diff_apply( fd_diff_batch_t const * batch, uint8_t * data, size_t * sz, size_t cap ) {
  size_t len = *sz;
  if( len>cap ) return -1;
  for( size_t i=0; i<batch->update_cnt; i++ ) {
    fd_diff_update_t const * run = batch->updates+i;
    if( run->length && (!run->data || run->offset>cap || run->length>cap-run->offset) ) return -1;
  }
  for( size_t i=0; i<batch->update_cnt; i++ ) {
    fd_diff_update_t const * run = batch->updates+i;
    if( !run->length ) {
      if( len>run->offset ) len = run->offset;
      continue;
    }
    if( len<run->offset ) memset( data+len, 0, run->offset-len );
    memcpy( data+run->offset, run->data, run->length );
    size_t end = (size_t)run->offset + run->length;
    if( len<end ) len = end;
  }
  *sz = batch->update_cnt ? len : 0;
  return 0;
}
