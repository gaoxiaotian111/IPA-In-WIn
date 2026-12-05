// xnu-10002.81.5 vm_page.h VM_CHECK_MEMORYSTATUS and vm_pageout.c
// vm_pressure_response: an unsigned 32-bit percent of reclaimable pages.
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/sysctl.h>
#include <unistd.h>
#define CHECK(x) do { if (!(x)) { fprintf(stderr,"memory level line %d: %s errno=%d\n",__LINE__,#x,errno); return 1; } } while (0)
static uint32_t level(void) {
    uint32_t value=UINT32_MAX;
    size_t size=sizeof value;
    if (sysctlbyname("kern.memorystatus_level",&value,&size,0,0) || size!=4) return UINT32_MAX;
    return value;
}
int main(void) {
    uint32_t before=level(); CHECK(before<=100);
    int mib[3]; size_t count=3;
    CHECK(sysctlnametomib("kern.memorystatus_level",mib,&count)==0 && count==2);
    uint32_t value=0; size_t size=sizeof value;
    CHECK(sysctl(mib,2,&value,&size,0,0)==0 && value==before);
    unsigned char shortbuf[4]={0x5a,0x5a,0x5a,0x5a}; size=3;
    CHECK(sysctl(mib,2,shortbuf,&size,0,0)==-1 && errno==ENOMEM && size==0 && shortbuf[0]==0x5a);
    size=4;
    CHECK(sysctl(mib,2,&value,&size,&value,4)==-1 && errno==EPERM);
    mib[2]=1;
    CHECK(sysctl(mib,3,&value,&size,0,0)==-1 && errno==EISDIR);
    const size_t bytes=128*1024*1024;
    volatile unsigned char *p=mmap(0,bytes,PROT_READ|PROT_WRITE,MAP_PRIVATE|MAP_ANON,-1,0);
    CHECK(p!=MAP_FAILED);
    for(size_t offset=0;offset<bytes;offset+=(size_t)getpagesize()) p[offset]=0x6b;
    uint32_t live=level(); CHECK(live<before);
    CHECK(munmap((void *)p,bytes)==0);
    uint32_t after=level(); CHECK(after>live && after<=100);
    printf("memory level: before=%u live=%u released=%u; MIB, widths, errors and live pressure verified\n",before,live,after);
    return 0;
}
