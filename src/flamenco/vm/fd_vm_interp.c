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

  for( uint i=0U; i<FD_VM_DISPATCH_CNT; i++ ) {
    struct fd_vm_dispatch_entry * e = &cache->entry[i];
    if( e->text!=vm->text || e->generation!=generation ) continue;
    e->active++;
    int result = exec_prepared( vm, cache->target[i] );
    e->active--;
    return result;
  }

  int err = fd_vm_exec_notrace( vm );
  /* Prepare only on reuse of a long path. */
  if( vm->ic < vm->text_cnt/2UL ) return err;
  uint idx = cache->next++ % FD_VM_DISPATCH_CNT;
  struct fd_vm_dispatch_entry * e = &cache->entry[idx];
  if( e->active ) return err; /* CPI parent */
  e->text       = vm->text;
  e->generation = generation;
  cache->target[idx][0] = NULL;
  return err;
}
