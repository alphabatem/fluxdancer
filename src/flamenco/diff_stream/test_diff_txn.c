#include "fd_diff_txn.h"
#include "../runtime/tests/fd_svm_mini.h"
#include "../../ballet/pb/fd_pb_tokenize.h"
#include "../../disco/fd_txn_p.h"
#include <stdio.h>

static fd_txn_p_t packet;
static fd_txn_out_t out;
static uchar encoded[FD_DIFF_TXN_MAX];

static fd_pb_inbuf_t
field( fd_pb_inbuf_t msg, uint id, ulong * value ) {
  fd_pb_tlv_t t;
  while( fd_pb_tlv_read( &msg, &t ) ) {
    uchar const * bytes=fd_pb_tlv_skip( &msg, &t );
    FD_TEST( bytes );
    if( t.field_id!=id ) continue;
    if( value ) *value=t.varint;
    return (fd_pb_inbuf_t){ bytes, bytes+(t.wire_type==FD_PB_WIRE_TYPE_LEN ? t.len : 0UL) };
  }
  return (fd_pb_inbuf_t){0};
}

static ulong
number( fd_pb_inbuf_t msg, uint id ) {
  ulong n;
  FD_TEST( field( msg, id, &n ).cur );
  return n;
}

int
main( int argc, char ** argv ) {
  ulong iters=fd_env_strip_cmdline_ulong( &argc, &argv, "--bench-iters", NULL, 0UL );
  fd_svm_mini_limits_t limits[1];
  fd_svm_mini_t * mini=fd_svm_test_boot( &argc, &argv, fd_svm_mini_limits_default( limits ) );
  fd_svm_mini_params_t params[1];
  fd_bank_t * bank=fd_svm_mini_bank( mini, fd_svm_mini_reset( mini, fd_svm_mini_params_default( params ) ) );
  uchar mint_data[512]={0}, pre[166]={1}, post[166]={1};
  fd_acc_t mint={ .lamports=1, .data=mint_data, .data_len=sizeof(mint_data), .pubkey={1} };
  FD_TEST( fd_base58_decode_32( "TokenzQdBNbLqP5VEhdkAS6EPFLC1PHnBqCXEpPxuEb", mint.owner ) );
  mint_data[44]=6; mint_data[45]=1; mint_data[165]=1;
  fd_svm_mini_put_account_rooted( mini, &mint );
  uchar prefix[46]={0}, owner[32];
  ulong lamports, len;
  int exec;
  FD_TEST( fd_accdb_read_one_prefix( mini->runtime->accdb, bank->accdb_fork_id, mint.pubkey, &lamports,
                                    &exec, owner, prefix, 45, &len )!=FD_ACCDB_READ_ONE_NOCACHE_MISS );
  FD_TEST( len==sizeof(mint_data) && prefix[44]==6 && !prefix[45] );
  fd_acc_t a={ .data=post, .prior_data=pre, .data_len=166, .prior_data_len=166, .lamports=4, .prior_lamports=8 };
  memcpy( a.owner, mint.owner, 32 ); memcpy( a.prior_owner, mint.owner, 32 );
  pre[64]=9; post[64]=2; pre[108]=post[108]=1; pre[165]=post[165]=2;
  out.accounts.keys[0].uc[0]=7;
  fd_acc_t program={0};
  memcpy( out.accounts.keys[1].uc, mint.owner, 32 ); out.accounts.account[1]=&program; out.accounts.account_acquired[1]=1;
  out.accounts.account[0]=&a; out.accounts.cnt=2; out.accounts.is_setup=1; out.accounts.account_acquired[0]=1;
  out.err.txn_err=FD_RUNTIME_TXN_ERR_INSTRUCTION_ERROR; out.err.exec_err=FD_EXECUTOR_INSTR_ERR_CUSTOM_ERR; out.err.custom_err=42;
  out.details.return_data.len=1; out.details.return_data.data[0]=17;
  fd_txn_in_t in={ .txn=&packet };
  packet.payload_sz=1;
  mini->runtime->log.log_collector->disabled=0;
  mini->runtime->log.log_collector->buf_sz=0;
  mini->runtime->instr.trace_length=3;
  mini->runtime->instr.cpi_outer[2]=2;
  fd_instr_info_t * ix=mini->runtime->instr.trace+2;
  ix->program_id=3; ix->stack_height=2; ix->data_sz=1; ix->data[0]=55; ix->acct_cnt=1; ix->accounts[0].index_in_transaction=7;
  for( int written=0; written<=1; written++ ) {
    a.commit=written;
    ulong n=fd_diff_txn_encode( encoded, sizeof(encoded), mini->runtime, bank, &in, &out );
    FD_TEST( n );
    fd_pb_inbuf_t r={encoded,encoded+n}, acc=field(r,5,NULL), before=field(acc,5,NULL), after=field(acc,6,NULL), inner=field(r,7,NULL);
    FD_TEST( number(r,14)==42 && *field(r,9,NULL).cur==17 );
    FD_TEST( number(inner,1)==1 && number(inner,2)==2 && *field(inner,4,NULL).cur==7 && *field(inner,5,NULL).cur==55 );
    FD_TEST( !memcmp( field(acc,4,NULL).cur, out.accounts.keys[0].uc, 32 ) );
    FD_TEST( number(acc,1)==8 && number(acc,2)==(written ? 4UL : 8UL) );
    FD_TEST( number(before,3)==9 && number(after,3)==(written ? 2UL : 9UL) && number(after,4)==1 && number(after,5)==6 );
  }
  if( iters ) {
    long start=fd_log_wallclock();
    ulong bytes=0UL;
    for( ulong i=0; i<iters; i++ ) bytes+=fd_diff_txn_encode( encoded, sizeof(encoded), mini->runtime, bank, &in, &out );
    double elapsed=(double)(fd_log_wallclock()-start);
    printf( "Token-2022 and CPI encoder: %.0f results/s, %.0f bytes/result\n", (double)iters*1e9/elapsed, (double)bytes/(double)iters );
  }
  out.details.exec_start_ticks=LONG_MAX; out.details.return_data.len=0; out.err.is_fees_only=1;
  ulong n=fd_diff_txn_encode( encoded, sizeof(encoded), mini->runtime, bank, &in, &out );
  fd_pb_inbuf_t r={encoded,encoded+n};
  FD_TEST( number(r,15)==1 && !field(r,6,NULL).cur && !field(r,7,NULL).cur );
  FD_TEST( !fd_diff_txn_encode( encoded, 1, mini->runtime, bank, &in, &out ) );

  out.err.is_fees_only=0; out.accounts.is_writable[2]=1;
  uchar prior[166]={0};
  prior[44]=7; prior[45]=1; prior[165]=1; mint_data[44]=9;
  mint.prior_data=prior; mint.prior_data_len=sizeof(prior); mint.prior_lamports=1;
  memcpy( mint.prior_owner, mint.owner, 32 );
  out.accounts.keys[2].uc[0]=1; out.accounts.cnt=3; out.accounts.account[2]=&mint; out.accounts.account_acquired[2]=1;
  for( int written=0; written<=1; written++ ) {
    if( written ) memset( &out.err, 0, sizeof(out.err) );
    mint.commit=written;
    ulong sz=fd_diff_txn_encode( encoded, sizeof(encoded), mini->runtime, bank, &in, &out );
    fd_pb_inbuf_t msg={encoded,encoded+sz}, token=field(msg,5,NULL);
    FD_TEST( number(field(token,5,NULL),5)==7 && number(field(token,6,NULL),5)==(written ? 9UL : 7UL) );
  }
  fd_svm_test_halt( mini );
  return 0;
}
