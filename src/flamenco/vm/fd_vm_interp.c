#include "fd_vm_base.h"
#include "fd_vm_private.h"
#include "../../ballet/murmur3/fd_murmur3.h"
#include "../runtime/tests/fd_dump_pb.h"

int
fd_vm_exec_notrace( fd_vm_t * vm ) {

# undef FD_VM_INTERP_EXE_TRACING_ENABLED

  ulong const * FD_RESTRICT text = vm->text;

  int err = FD_VM_SUCCESS;

  /* Run the VM */
# include "fd_vm_interp_core.c"

  return err;
}

int
fd_vm_exec_trace( fd_vm_t * vm ) {

# define FD_VM_INTERP_EXE_TRACING_ENABLED 1

  ulong const * FD_RESTRICT text = vm->text;

  int err = FD_VM_SUCCESS;

  /* Run the VM */
# include "fd_vm_interp_core.c"

# undef FD_VM_INTERP_EXE_TRACING_ENABLED

  return err;
}

static int
exec_prepared( fd_vm_t * vm, void const ** target ) {
  ulong const * FD_RESTRICT text = vm->text;
  int err = FD_VM_SUCCESS;
# define FD_VM_INTERP_CACHED 1
# include "fd_vm_interp_core.c"
# undef FD_VM_INTERP_CACHED
  return err;
}

int
fd_vm_exec_cached( fd_vm_t *               vm,
                   struct fd_vm_dispatch * cache,
                   uint                    generation ) {
  if( FD_UNLIKELY( vm->trace || !generation || generation==UINT_MAX ||
                   vm->text_cnt<512UL || vm->text_cnt>FD_VM_DISPATCH_TEXT_MAX ) )
    return fd_vm_exec( vm );

  uint idx = (uint)( fd_ulong_hash( (ulong)vm->text ) % FD_VM_DISPATCH_CNT );
  struct fd_vm_dispatch_entry * e = cache->entry + idx;
  if( e->text!=vm->text || e->generation!=generation ) {
    if( e->active ) return fd_vm_exec_notrace( vm );
    e->text       = vm->text;
    e->generation = generation;
    e->end        = 0U;
    e->work       = 0UL;
  }

  /* Amortize preparation over repeated calls, including short paths. */
  if( !e->end && e->work>=vm->text_cnt*3UL/2UL ) {
    uint n = (uint)vm->text_cnt;
    uint start = cache->cursor+n<=FD_VM_DISPATCH_TARGET_CNT ? cache->cursor : 0U;
    for( uint j=0U; j<FD_VM_DISPATCH_CNT; j++ ) {
      struct fd_vm_dispatch_entry * old = cache->entry+j;
      if( old->end<=start || old->start>=start+n ) continue;
      if( old->active ) return fd_vm_exec_notrace( vm ); /* CPI parent */
      old->end  = 0U;
      old->work = 0UL;
    }
    e->start = start;
    e->end   = start+n;
    cache->cursor = e->end;
    cache->target[start] = NULL;
  }

  e->active++;
  int result = e->end ? exec_prepared( vm, cache->target+e->start ) : fd_vm_exec_notrace( vm );
  if( !e->end ) e->work += vm->ic;
  e->active--;
  return result;
}
