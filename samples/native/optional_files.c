// What a game does while it looks for thousands of optional files: names that are
// in neither the app nor its documents, and a line of output for each.
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
static double now(void) { return clock_gettime_nsec_np(CLOCK_UPTIME_RAW) / 1e6; }
int main(int argc, char **argv) {
    const int count = argc > 1 ? atoi(argv[1]) : 6600;
    char bundle[1024], documents[1024], path[2048];
    strcpy(bundle, argv[0]);
    *strrchr(bundle, '/') = 0;
    snprintf(documents, sizeof documents, "%s/Documents", getenv("HOME"));
    const char *roots[2] = {bundle, documents};
    double times[5] = {0};
    for (int i = 0; i < count; ++i)
        for (int r = 0; r < 2; ++r) {
            struct stat s;
            snprintf(path, sizeof path, "%s/cookeddata/game/content/shaders/library-%d.metallib", roots[r], i);
            double t = now();
            if (!stat(path, &s) || errno != ENOENT) return 2;
            times[r] += now() - t; t = now();
            if (open(path, O_RDONLY) >= 0 || errno != ENOENT) return 3;
            times[2 + r] += now() - t;
        }
    const double t = now();
    for (int i = 0; i < count; ++i)
        for (int line = 0; line < 6; ++line) { printf("LogShaderLibrary: Display: the optional library %d of the map is not in the package, line %d, and the search goes on\n", i, line); fflush(stdout); }
    times[4] = now() - t;
    fprintf(stderr, "%d names: stat app %.1f ms, stat documents %.1f, open app %.1f, open documents %.1f, %d lines %.1f ms\n", count, times[0], times[1], times[2], times[3], 6 * count, times[4]);
    return 0;
}
