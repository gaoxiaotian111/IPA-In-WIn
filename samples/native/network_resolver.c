#include <arpa/inet.h>
#include <arpa/nameser.h>
#include <resolv.h>
#include <stdio.h>
#include <string.h>
#define CHECK(x) do { if (!(x)) { printf("resolver line %d\n", __LINE__); return 1; } } while (0)
int main(int argc, char** argv) {
    struct __res_state state = {0};
    CHECK(res_ninit(&state) == 0);
    CHECK(state.nscount > 0);
    for (int i = 0; i < state.nscount; ++i) {
        if (state.nsaddr_list[i].sin_family == AF_INET) {
            CHECK(state.nsaddr_list[i].sin_addr.s_addr != INADDR_ANY);
            printf("resolver %s\n", inet_ntoa(state.nsaddr_list[i].sin_addr));
        }
    }
    if (argc > 1) {
        unsigned char answer[4096];
        int size = res_nquery(&state, argv[1], ns_c_in, ns_t_a, answer, sizeof answer);
        CHECK(size > 0);
        ns_msg message;
        CHECK(ns_initparse(answer, size, &message) == 0 && ns_msg_count(message, ns_s_an) > 0);
        printf("resolver answer bytes %d\n", size);
    }
    res_ndestroy(&state);
    puts("host DNS configuration and libresolv verified");
    return 0;
}
