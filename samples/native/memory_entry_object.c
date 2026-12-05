// xnu-10002.81.5 vm_user.c mach_make_memory_entry_internal: without
// MAP_MEM_VM_SHARE, vm_map_copy_extract stops after its first map entry.
#include <mach/mach.h>
#include <stdio.h>
#include <stdint.h>
#include <string.h>
extern kern_return_t mach_make_memory_entry_64(mach_port_t, memory_object_size_t *, memory_object_offset_t,
                                               vm_prot_t, mach_port_t *, mach_port_t);
extern kern_return_t mach_vm_allocate(mach_port_t, mach_vm_address_t *, mach_vm_size_t, int);
extern kern_return_t mach_vm_deallocate(mach_port_t, mach_vm_address_t, mach_vm_size_t);
extern kern_return_t mach_vm_protect(mach_port_t, mach_vm_address_t, mach_vm_size_t, boolean_t, vm_prot_t);
extern kern_return_t mach_vm_map(mach_port_t, mach_vm_address_t *, mach_vm_size_t, mach_vm_offset_t,
                                 int, mach_port_t, memory_object_offset_t, boolean_t,
                                 vm_prot_t, vm_prot_t, vm_inherit_t);
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"memory object line %d: %s\n",__LINE__,#x); return 1; } } while (0)
int main(void) {
    mach_port_t task=mach_task_self(), entry=MACH_PORT_NULL;
    mach_vm_size_t page=vm_page_size;
    mach_vm_address_t source=0, alias=0;
    CHECK(mach_vm_allocate(task,&source,3*page,VM_FLAGS_ANYWHERE)==KERN_SUCCESS);
    for (unsigned i=0;i<3*page;i++) ((unsigned char *)source)[i]=(unsigned char)(i*13+i/page);
    memory_object_size_t size=3*page;
    puts("memory object: create default read-only entry"); fflush(stdout);
    CHECK(mach_make_memory_entry_64(task,&size,source,VM_PROT_READ,&entry,MACH_PORT_NULL)==KERN_SUCCESS);
    CHECK(size==3*page && entry!=MACH_PORT_NULL);
    mach_vm_address_t snapshot=0;
    CHECK(mach_vm_map(task,&snapshot,page,0,VM_FLAGS_ANYWHERE,entry,page,TRUE,
                     VM_PROT_READ,VM_PROT_READ,VM_INHERIT_NONE)==KERN_SUCCESS);
    unsigned char previous=((unsigned char *)source)[page+31];
    ((unsigned char *)source)[page+31]^=0x55;
    CHECK(((unsigned char *)snapshot)[31]==previous);
    CHECK(mach_vm_deallocate(task,snapshot,page)==KERN_SUCCESS);
    mach_port_t writable=0;
    size=3*page;
    CHECK(mach_make_memory_entry_64(task,&size,source,VM_PROT_READ|VM_PROT_WRITE,&writable,0)==KERN_SUCCESS);
    snapshot=0;
    CHECK(mach_vm_map(task,&snapshot,page,0,VM_FLAGS_ANYWHERE,writable,0,TRUE,
                     VM_PROT_READ|VM_PROT_WRITE,VM_PROT_READ|VM_PROT_WRITE,VM_INHERIT_NONE)==KERN_SUCCESS);
    previous=*(unsigned char *)source;
    *(unsigned char *)snapshot^=0x33;
    CHECK(*(unsigned char *)source==previous);
    CHECK(mach_port_deallocate(task,writable)==KERN_SUCCESS);
    CHECK(mach_vm_deallocate(task,snapshot,page)==KERN_SUCCESS);
    // Replace a mapped middle page, preserving both neighbours and copying
    // before detaching a possibly overlapping source view.
    mach_vm_address_t destination=0;
    CHECK(mach_vm_allocate(task,&destination,3*page,VM_FLAGS_ANYWHERE)==KERN_SUCCESS);
    memset((void *)destination,0x64,3*page);
    snapshot=destination+page;
    CHECK(mach_vm_map(task,&snapshot,page,0,VM_FLAGS_OVERWRITE,entry,page,TRUE,
                     VM_PROT_READ,VM_PROT_READ,VM_INHERIT_NONE)==KERN_SUCCESS);
    CHECK(snapshot==destination+page && *(unsigned char *)destination==0x64 &&
          *(unsigned char *)(destination+2*page)==0x64);
    CHECK(!memcmp((void *)snapshot,(void *)(source+page),page));
    CHECK(mach_vm_deallocate(task,destination,3*page)==KERN_SUCCESS);
    // Single-object handles allow a page-aligned subrange mapping.
    CHECK(mach_vm_map(task,&alias,page,0,VM_FLAGS_ANYWHERE,entry,page,FALSE,
                     VM_PROT_READ,VM_PROT_READ,VM_INHERIT_NONE)==KERN_SUCCESS);
    CHECK(!memcmp((void *)alias,(void *)(source+page),page));
    ((unsigned char *)source)[page+31]=0xa7;
    CHECK(((unsigned char *)alias)[31]==0xa7);
    CHECK(mach_vm_protect(task,alias,page,FALSE,VM_PROT_WRITE)==KERN_PROTECTION_FAILURE);
    CHECK(mach_vm_deallocate(task,source,3*page)==KERN_SUCCESS);
    CHECK(mach_port_deallocate(task,entry)==KERN_SUCCESS);
    CHECK(((unsigned char *)alias)[31]==0xa7);
    CHECK(mach_vm_deallocate(task,alias,page)==KERN_SUCCESS);

    source=0;
    CHECK(mach_vm_allocate(task,&source,3*page,VM_FLAGS_ANYWHERE)==KERN_SUCCESS);
    memset((void *)source,0x37,3*page);
    CHECK(mach_vm_protect(task,source+page,page,FALSE,VM_PROT_READ)==KERN_SUCCESS);
    // The first map entry limits the returned size, even with a mapped next entry.
    size=3*page;
    CHECK(mach_make_memory_entry_64(task,&size,source+13,0x100000|VM_PROT_READ,&entry,0)==KERN_SUCCESS);
    CHECK(size==page-13);
    alias=0;
    CHECK(mach_vm_map(task,&alias,size,0,VM_FLAGS_ANYWHERE|0x100000,entry,0,FALSE,
                     VM_PROT_READ,VM_PROT_READ,VM_INHERIT_NONE)==KERN_SUCCESS);
    CHECK(alias%page==13 && *(unsigned char *)alias==0x37);
    CHECK(mach_vm_deallocate(task,alias-13,page)==KERN_SUCCESS);
    CHECK(mach_port_deallocate(task,entry)==KERN_SUCCESS);
    size=page;
    CHECK(mach_make_memory_entry_64(task,&size,source+page,VM_PROT_READ|VM_PROT_WRITE,&entry,0)==KERN_PROTECTION_FAILURE);
    size=page;
    CHECK(mach_make_memory_entry_64(task,&size,source+page,0x40|VM_PROT_READ|VM_PROT_WRITE,&entry,0)==KERN_SUCCESS);
    CHECK(mach_port_deallocate(task,entry)==KERN_SUCCESS);
    size=0;
    CHECK(mach_make_memory_entry_64(task,&size,source,VM_PROT_READ,&entry,0)==KERN_INVALID_ARGUMENT);
    CHECK(mach_vm_deallocate(task,source,3*page)==KERN_SUCCESS);
    size=page;
    CHECK(mach_make_memory_entry_64(task,&size,source,VM_PROT_READ,&entry,0)==KERN_INVALID_ADDRESS);
    // Export real shared-cache text. Its file object must stay alive through
    // both an alias and a private copy after the named port is released.
    source=(uintptr_t)&strlen & ~(page-1);
    size=page;
    CHECK(mach_make_memory_entry_64(task,&size,source,VM_PROT_READ,&entry,0)==KERN_SUCCESS);
    alias=0; snapshot=0;
    CHECK(mach_vm_map(task,&alias,page,0,VM_FLAGS_ANYWHERE,entry,0,FALSE,
                     VM_PROT_READ,VM_PROT_READ,VM_INHERIT_NONE)==KERN_SUCCESS);
    CHECK(mach_vm_map(task,&snapshot,page,0,VM_FLAGS_ANYWHERE,entry,0,TRUE,
                     VM_PROT_READ,VM_PROT_READ,VM_INHERIT_NONE)==KERN_SUCCESS);
    CHECK(mach_port_deallocate(task,entry)==KERN_SUCCESS);
    CHECK(!memcmp((void *)alias,(void *)source,page));
    CHECK(!memcmp((void *)snapshot,(void *)source,page));
    CHECK(mach_vm_deallocate(task,alias,page)==KERN_SUCCESS);
    CHECK(mach_vm_deallocate(task,snapshot,page)==KERN_SUCCESS);
    puts("memory object: subranges, private snapshots, live aliases, clipped size, masks and retained lifetime verified");
    return 0;
}
