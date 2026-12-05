#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
// XNU bsd/dev/arm/systemcalls.c arm_get_u64_syscall_args: x16=0,
// syscall number in x0, arguments from x1. Test entry routing as well as errors.
struct Result {uint64_t first,second;unsigned error;};
static struct Result indirect(uint64_t number,uint64_t a,uint64_t b,uint64_t count){
    register uint64_t x0 __asm("x0")=number,x1 __asm("x1")=a,x2 __asm("x2")=b,x3 __asm("x3")=count;
    register uint64_t x16 __asm("x16")=0;unsigned error;
    __asm volatile("svc #0x80\n cset %w[error],cs" : "+r"(x0),"+r"(x1),"+r"(x2),"+r"(x3),[error]"=r"(error) : "r"(x16) : "memory","cc");
    return (struct Result){x0,x1,error};
}
#define CHECK(x) do{if(!(x)){printf("indirect line %d\n",__LINE__);return 1;}}while(0)
int main(void){
    struct Result pid=indirect(20,0,0,0);CHECK(!pid.error && pid.first==getpid());
    struct Result bad=indirect(6,-1,0,0);CHECK(bad.error && bad.first==9);
    struct Result p=indirect(42,0,0,0);CHECK(!p.error && p.first!=p.second);
    struct Result w=indirect(4,p.second,(uint64_t)"pipe",4);CHECK(!w.error && w.first==4);
    char data[4];struct Result r=indirect(3,p.first,(uint64_t)data,4);CHECK(!r.error && r.first==4 && !memcmp(data,"pipe",4));
    CHECK(!indirect(6,p.first,0,0).error && !indirect(6,p.second,0,0).error);
    puts("indirect syscall entry, error carry, pipe dual result and I/O verified");return 0;
}
