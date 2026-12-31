#include "fd_diff_txn.h"
#include "../runtime/fd_bank.h"
#include "../runtime/fd_system_ids.h"
#include "../log_collector/fd_log_collector_base.h"
#include "../../ballet/pb/fd_pb_encode.h"
#include "../../disco/fd_txn_p.h"

FD_STATIC_ASSERT( FD_TPU_MTU + sizeof(fd_txn_return_data_t) + sizeof(fd_log_collector_t) + 256UL +
                  MAX_TX_ACCOUNT_LOCKS*256UL + (FD_MAX_INSTRUCTION_TRACE_LENGTH+1UL)*
                  (FD_INSTR_DATA_MAX+FD_TXN_INSTR_ACCT_MAX+64UL) <= FD_DIFF_TXN_MAX, result_bound );

/* TokenzQdBNbLqP5VEhdkAS6EPFLC1PHnBqCXEpPxuEb */
static uchar const token_2022[32] = {
  0x06, 0xdd, 0xf6, 0xe1, 0xee, 0x75, 0x8f, 0xde, 0x18, 0x42, 0x5d, 0xbc, 0xe4, 0x6c, 0xcd, 0xda,
  0xb6, 0x1a, 0xfc, 0x4d, 0x83, 0xb9, 0x0d, 0x27, 0xfe, 0xbd, 0xf9, 0x28, 0xd8, 0xa1, 0x8b, 0xfc };

struct txn_view {
  fd_runtime_t * rt;
  fd_accdb_fork_id_t fork_id;
  fd_txn_out_t const * out;
  uchar mint[32], program[32];
  int cached, decimals, has_token_program, prefetched[2];
  uchar skip_token[MAX_TX_ACCOUNT_LOCKS];
};

/* Overlap cold mint reads. Each balance still resolves its own visible version. */
static void
prefetch_mints( struct txn_view const * v, uchar const * mint, uchar const * program ) {
  fd_txn_out_t const * out=v->out;
  if( !out->accounts.is_setup ) return;
  int extended=!memcmp( program, token_2022, 32 );
  for( ulong i=0; i<out->accounts.cnt; i++ ) {
    if( v->skip_token[i] || !out->accounts.account_acquired[i] ) continue;
    fd_acc_t const * a=out->accounts.account[i];
    if( !a->prior_lamports || a->prior_data_len<165UL || memcmp( a->prior_owner, program, 32 ) ) continue;
    if( a->prior_data_len!=165UL && (!extended || a->prior_data_len==355UL || a->prior_data[165]!=2) ) continue;
    if( !memcmp( a->prior_data, mint, 32 ) || !memcmp( a->prior_data, fd_solana_spl_native_mint_id.uc, 32 ) ) continue;
    fd_accdb_readahead_prefix( v->rt->accdb, a->prior_data, extended ? 166UL : 82UL );
  }
}

static int
mint_decimals( struct txn_view * v, uchar const * mint, uchar const * program, int post, int closing, int extended ) {
  if( !memcmp( mint, fd_solana_spl_native_mint_id.uc, 32 ) ) return 9;
  uchar bytes[166], owner[32];
  uchar const * data=bytes;
  uchar const * mint_owner=owner;
  ulong len=0UL, lamports=0UL;
  int exec;
  ulong idx=fd_runtime_find_index_of_account( v->out, (fd_pubkey_t const *)mint );
  fd_acc_t const * a=(idx!=ULONG_MAX && v->out->accounts.is_setup && v->out->accounts.account_acquired[idx])
                     ? v->out->accounts.account[idx] : NULL;
  if( a ) {
    int current=post && a->commit;
    data=current ? a->data : a->prior_data;
    len=current ? a->data_len : a->prior_data_len;
    lamports=current ? a->lamports : a->prior_lamports;
    mint_owner=current ? a->owner : a->prior_owner;
  } else {
    if( v->cached && !memcmp( mint, v->mint, 32 ) && !memcmp( program, v->program, 32 ) ) return v->decimals;
    /* Start other mint reads before blocking on the first one in a bulk close. */
    if( FD_UNLIKELY( closing && !v->cached && v->out->accounts.cnt>=16UL ) ) {
      v->prefetched[extended]=1;
      prefetch_mints( v, mint, program );
    }
    int src=fd_accdb_read_one_prefix( v->rt->accdb, v->fork_id, mint, &lamports, &exec, owner, bytes, sizeof(bytes), &len );
    if( FD_UNLIKELY( !v->prefetched[extended] && src==FD_ACCDB_READ_ONE_NOCACHE_DISK ) ) {
      v->prefetched[extended]=1;
      prefetch_mints( v, mint, program );
    }
  }
  int decimals=-1;
  if( lamports && !memcmp( mint_owner, program, 32 ) &&
      (len==82UL || (len>165UL && len!=355UL && extended && data[165]==1)) && data[45]==1 )
    decimals=data[44];
  if( !a ) { memcpy( v->mint, mint, 32 ); memcpy( v->program, program, 32 ); v->cached=1; v->decimals=decimals; }
  return decimals;
}

static int
token_balance( fd_pb_encoder_t * p, uint tag, struct txn_view * v, ulong lamports,
               uchar const * owner, uchar const * data, ulong len, int closing ) {
  if( !lamports || len<165UL || len==355UL ) return 1;
  int extended=!memcmp( owner, token_2022, 32 );
  if( !extended && memcmp( owner, fd_solana_spl_token_id.uc, 32 ) ) return 1;
  if( (len!=165UL && (!extended || data[165]!=2)) || (data[108]!=1 && data[108]!=2) ||
      FD_LOAD( uint, data+72 )>1U || FD_LOAD( uint, data+109 )>1U || FD_LOAD( uint, data+129 )>1U ) return 1;
  int decimals=mint_decimals( v, data, owner, tag==6, closing, extended );
  return fd_pb_submsg_open( p, tag ) && fd_pb_push_bytes( p, 1, data, 32 ) &&
         fd_pb_push_bytes( p, 2, data+32, 32 ) && fd_pb_push_uint64( p, 3, FD_LOAD( ulong, data+64 ) ) &&
         (!extended || fd_pb_push_bool( p, 4, 1 )) && (decimals<0 || fd_pb_push_uint32( p, 5, (uint)decimals )) &&
         fd_pb_submsg_close( p );
}

static int
account( fd_pb_encoder_t * p, struct txn_view * v, ulong i, ulong static_cnt ) {
  fd_txn_out_t const * out=v->out;
  uchar const * key=out->accounts.keys[i].uc;
  uchar bytes[166];
  fd_acc_t fallback={ .prior_data=bytes };
  fd_acc_t const * a=out->accounts.is_setup && out->accounts.account_acquired[i] ? out->accounts.account[i] : NULL;
  if( !a ) {
    fd_accdb_read_one_prefix( v->rt->accdb, v->fork_id, key, &fallback.prior_lamports, &fallback.prior_executable,
                              fallback.prior_owner, bytes, sizeof(bytes), &fallback.prior_data_len );
    a=&fallback;
  }
  /* Failed transactions may leave speculative bytes on uncommitted handles. */
  int written=a->commit;
  ulong balance=written ? a->lamports : a->prior_lamports;
  if( !fd_pb_submsg_open( p, 5 ) || !fd_pb_push_uint64( p, 1, a->prior_lamports ) || !fd_pb_push_uint64( p, 2, balance ) ||
      (out->accounts.is_writable[i] && !fd_pb_push_bool( p, 3, 1 )) ||
      (i>=static_cnt && !fd_pb_push_bytes( p, 4, key, 32 )) ) return 0;
  if( v->has_token_program && !v->skip_token[i] ) {
    if( !token_balance( p, 5, v, a->prior_lamports, a->prior_owner, a->prior_data, a->prior_data_len, !balance ) ||
        !token_balance( p, 6, v, balance, written ? a->owner : a->prior_owner, written ? a->data : a->prior_data,
                        written ? a->data_len : a->prior_data_len, 0 ) ) return 0;
  }
  return !!fd_pb_submsg_close( p );
}

static int
trace( fd_pb_encoder_t * p, fd_runtime_t const * rt ) {
  for( ulong i=0; i<rt->instr.trace_length; i++ ) {
    fd_instr_info_t const * ix=rt->instr.trace+i;
    uint outer=rt->instr.cpi_outer[i];
    if( !outer ) continue;
    uchar indices[FD_TXN_INSTR_ACCT_MAX];
    for( ushort j=0; j<ix->acct_cnt; j++ ) indices[j]=(uchar)ix->accounts[j].index_in_transaction;
    if( !fd_pb_submsg_open( p, 7 ) || !fd_pb_push_uint32( p, 1, outer-1U ) ||
        !fd_pb_push_uint32( p, 2, ix->stack_height ) || !fd_pb_push_uint32( p, 3, ix->program_id ) ||
        !fd_pb_push_bytes( p, 4, indices, ix->acct_cnt ) || !fd_pb_push_bytes( p, 5, ix->data, ix->data_sz ) ||
        !fd_pb_submsg_close( p ) ) return 0;
  }
  return 1;
}

ulong
fd_diff_txn_encode( uchar * dst, ulong cap, fd_runtime_t * rt, fd_bank_t const * bank,
                    fd_txn_in_t const * in, fd_txn_out_t const * out ) {
  fd_pb_encoder_t p[1];
  fd_pb_encoder_init( p, dst, cap );
  struct txn_view v={ .rt=rt, .fork_id=bank->accdb_fork_id, .out=out };
  fd_compute_budget_details_t const * cb=&out->details.compute_budget;
  if( !fd_pb_push_bytes( p, 1, in->txn->payload, in->txn->payload_sz ) ||
      !fd_pb_push_uint64( p, 2, out->details.execution_fee+out->details.priority_fee ) ||
      !fd_pb_push_uint64( p, 3, fd_ulong_sat_sub( cb->compute_unit_limit, cb->compute_meter ) ) ||
      !fd_pb_push_uint64( p, 4, fd_transaction_cost_sum( &out->details.txn_cost ) ) ||
      !fd_pb_push_uint64( p, 17, out->details.priority_fee ) ) return 0;
  fd_sol_sysvar_clock_t clock;
  if( fd_sysvar_cache_clock_read( rt->sysvar_cache, &clock ) && !fd_pb_push_int64( p, 19, clock.unix_timestamp ) ) return 0;
  fd_txn_t const * txn=TXN(in->txn);
  if( txn->transaction_version==FD_TXN_VLEGACY && txn->signature_cnt<3 && txn->instr_cnt==1 &&
      !memcmp( in->txn->payload+txn->acct_addr_off+32UL*txn->instr[0].program_id, fd_solana_vote_program_id.uc, 32 ) &&
      !fd_pb_push_bool( p, 18, 1 ) ) return 0;
  for( ulong i=0; i<out->accounts.cnt; i++ ) {
    uchar const * key=out->accounts.keys[i].uc;
    if( memcmp( key, fd_solana_spl_token_id.uc, 32 ) && memcmp( key, token_2022, 32 ) ) continue;
    v.has_token_program=1; v.skip_token[i]=1;
  }
  if( v.has_token_program )
    for( ulong j=0; j<txn->instr_cnt; j++ ) v.skip_token[txn->instr[j].program_id]=1;
  for( ulong i=0; i<out->accounts.cnt; i++ )
    if( !account( p, &v, i, txn->acct_addr_cnt ) ) return 0;
  if( out->details.exec_start_ticks!=LONG_MAX ) {
    fd_log_collector_t const * log=rt->log.log_collector;
    FD_STATIC_ASSERT( FD_LOG_COLLECTOR_PROTO_TAG==(6U<<3 | 2U), log_messages_tag );
    if( !log || log->disabled || !trace( p, rt ) ) return 0;
    if( fd_pb_encoder_space(p)<log->buf_sz ) return 0;
    memcpy( p->cur, log->buf, log->buf_sz ); p->cur+=log->buf_sz;
  }
  if( out->details.return_data.len &&
      (!fd_pb_push_bytes( p, 8, out->details.return_data.program_id.uc, 32 ) ||
       !fd_pb_push_bytes( p, 9, out->details.return_data.data, out->details.return_data.len )) ) return 0;
  if( out->err.txn_err && !fd_pb_push_sint32( p, 10, out->err.txn_err ) ) return 0;
  if( out->err.txn_err==FD_RUNTIME_TXN_ERR_INSTRUCTION_ERROR &&
      (!fd_pb_push_sint32( p, 11, out->err.exec_err ) || !fd_pb_push_uint32( p, 12, (uint)out->err.exec_err_kind ) ||
       !fd_pb_push_uint32( p, 13, out->err.exec_err_idx ) ||
       (out->err.exec_err==FD_EXECUTOR_INSTR_ERR_CUSTOM_ERR && !fd_pb_push_uint32( p, 14, out->err.custom_err ))) ) return 0;
  if( out->err.is_fees_only && !fd_pb_push_bool( p, 15, 1 ) ) return 0;
  if( out->err.is_noop && !fd_pb_push_bool( p, 16, 1 ) ) return 0;
  return fd_pb_encoder_out_sz( p );
}
