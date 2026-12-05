#include <errno.h>
#include <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <arpa/inet.h>

// xnu-10002.81.5 bsd/sys/codesign.h and kern_proc.c csops_copy_token.
extern int csops_audittoken(pid_t, unsigned, void*, size_t, audit_token_t*);
extern int getiopolicy_np(int, int);
extern int setiopolicy_np(int, int, int);
int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "iopolicy")) {
        // xnu-10002.81.5 kern_resource.c: GET is unrestricted. SET of
        // IOPOL_TYPE_VFS_ALLOW_LOW_SPACE_WRITES checks the task entitlement.
        if (getiopolicy_np(9, 0) != 0) return 7;
        if (setiopolicy_np(9, 1, 1) != -1 || errno != EINVAL) return 8;
        if (setiopolicy_np(9, 0, 1) != -1 || errno != EPERM || getiopolicy_np(9, 0) != 0) return 9;
        puts("low-space writes denied, policy=0");
        return 0;
    }
    audit_token_t token;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &count)) return 1;
    uint32_t header[2] = {UINT32_MAX, UINT32_MAX};
    int rc = csops_audittoken(getpid(), 16, header, sizeof header, &token);
    if (argc == 1) {
        if (rc || header[0] != UINT32_MAX || header[1] != UINT32_MAX) return 2;
        puts("entitlements absent");
        return 0;
    }
    if (rc != -1 || errno != ERANGE || header[0] != 0) return 3;
    uint32_t size = ntohl(header[1]);
    if (size <= sizeof header || size > 65536) return 4;
    uint8_t *bytes = malloc(size);
    if (!bytes || csops_audittoken(getpid(), 16, bytes, size, &token)) return 5;
    if (csops_audittoken(getpid(), 16, NULL, 7, &token) != -1 || errno != ERANGE) return 6;
    for (uint32_t i = 0; i < size; ++i) printf("%02x", bytes[i]);
    puts("");
    free(bytes);
    return 0;
}
