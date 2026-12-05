// Linker-emitted data and function pointers exercise the 64-bit chained pager.
#include <stdio.h>
#include <string.h>

static const char value[] = "mapped";
static const char *volatile suffix = value + 1;
static size_t (*volatile length)(const char *) = strlen;

int main(void) {
    const char *s = suffix;
    size_t n = length(s);
    printf("pager suffix=%s length=%zu\n", s, n);
    return n != 5 || strcmp(s, "apped");
}
