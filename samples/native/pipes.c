#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/event.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

static void* writer(void* arg) {
    const int fd = *(int*)arg;
    const int ok = write(fd, "pipe", 4) == 4 && close(fd) == 0;
    return (void*)(long)!ok;
}

static int standard_streams(void) {
    int saved = dup(STDOUT_FILENO);
    int error_output = dup(STDERR_FILENO);
    int input = dup(STDIN_FILENO);
    if (saved < 0 || error_output < 0 || input < 0) return 24;
    char byte;
    if (read(input, &byte, 1) != 0 || write(input, "x", 1) != -1 || errno != EBADF ||
        read(saved, &byte, 1) != -1 || errno != EBADF) return 25;
    struct stat source, copy;
    if (fstat(STDOUT_FILENO, &source) || fstat(saved, &copy) || !S_ISFIFO(copy.st_mode) ||
        copy.st_ino != source.st_ino) return 26;
    if (fcntl(saved, F_SETFD, FD_CLOEXEC) || fcntl(STDOUT_FILENO, F_GETFD) ||
        fcntl(saved, F_SETFL, O_NONBLOCK) || !(fcntl(STDOUT_FILENO, F_GETFL) & O_NONBLOCK) ||
        fcntl(saved, F_SETFL, 0)) return 27;
    int high = fcntl(saved, F_DUPFD_CLOEXEC, 128);
    if (high != 128 || fcntl(high, F_GETFD) != FD_CLOEXEC || dup2(high, high) != high ||
        fcntl(high, F_GETFD) != FD_CLOEXEC || close(high)) return 28;
    int ends[2];
    if (pipe(ends) || dup2(ends[1], STDOUT_FILENO) != STDOUT_FILENO || close(ends[1])) return 29;
    if (write(STDOUT_FILENO, "p", 1) != 1 || read(ends[0], &byte, 1) != 1 || byte != 'p') return 30;
    if (write(saved, "saved stdout\n", 13) != 13 || write(error_output, "saved stderr\n", 13) != 13) return 31;
    if (close(STDOUT_FILENO) || write(STDOUT_FILENO, "x", 1) != -1 || errno != EBADF ||
        read(ends[0], &byte, 1) != 0 || dup(saved) != STDOUT_FILENO || close(ends[0])) return 32;
    struct iovec vectors[] = {{"restored ", 9}, {"stdout\n", 7}};
    if (writev(STDOUT_FILENO, vectors, 2) != 16 || fcntl(STDOUT_FILENO, F_GETFD) ||
        close(saved) || close(input) || close(error_output)) return 33;
    return 0;
}

int main(void) {
    int error = standard_streams();
    if (error) return error;
    int fd[2];
    if (pipe(fd) != 0 || fd[0] == fd[1]) return 1;
    int alias = dup(fd[0]);
    if (alias < 0 || fcntl(alias, F_SETFL, O_NONBLOCK) != 0) return 2;
    char content[8] = {0};
    if (read(fd[0], content, sizeof content) != -1 || errno != EAGAIN) return 3;
    if (write(fd[0], content, 1) != -1 || errno != EBADF) return 4;
    if (read(fd[1], content, 1) != -1 || errno != EBADF) return 5;
    int available = -1;
    if (write(fd[1], "ok", 2) != 2 || ioctl(alias, FIONREAD, &available) != 0 || available != 2) return 6;
    if (close(fd[0]) != 0 || read(alias, content, sizeof content) != 2 || memcmp(content, "ok", 2)) return 7;
    if (fcntl(alias, F_SETFL, 0) != 0) return 8;
    pthread_t thread;
    if (pthread_create(&thread, NULL, writer, &fd[1]) != 0) return 9;
    if (read(alias, content, sizeof content) != 4 || memcmp(content, "pipe", 4)) return 10;
    if (read(alias, content, sizeof content) != 0 || close(alias) != 0) return 11;
    void* result = NULL;
    if (pthread_join(thread, &result) != 0 || result) return 12;
    if (pipe(fd) != 0) return 13;
    int queue = kqueue();
    const struct timespec immediate = {0, 0};
    struct kevent watch, event;
    EV_SET(&watch, fd[0], EVFILT_READ, EV_ADD | EV_CLEAR, NOTE_LOWAT, 2, NULL);
    if (kevent(queue, &watch, 1, &event, 1, &immediate) != 0) return 14;
    if (write(fd[1], "a", 1) != 1 || kevent(queue, NULL, 0, &event, 1, &immediate) != 0) return 15;
    if (write(fd[1], "b", 1) != 1 || kevent(queue, NULL, 0, &event, 1, &immediate) != 1 ||
        event.ident != (uintptr_t)fd[0] || event.data != 2 || (event.flags & EV_EOF)) return 16;
    if (kevent(queue, NULL, 0, &event, 1, &immediate) != 0) return 17;
    if (close(fd[1]) != 0 || kevent(queue, NULL, 0, &event, 1, &immediate) != 1 ||
        event.data != 2 || !(event.flags & EV_EOF)) return 18;
    if (close(fd[0]) != 0 || kevent(queue, NULL, 0, &event, 1, &immediate) != 0) return 19;
    if (pipe(fd) != 0) return 20;
    EV_SET(&watch, fd[1], EVFILT_WRITE, EV_ADD, 0, 0, NULL);
    if (kevent(queue, &watch, 1, &event, 1, &immediate) != 1 || event.data < 512 ||
        (event.flags & EV_EOF)) return 21;
    if (close(fd[0]) != 0 || kevent(queue, NULL, 0, &event, 1, &immediate) != 1 ||
        event.data || !(event.flags & EV_EOF)) return 22;
    if (close(fd[1]) != 0 || close(queue) != 0) return 23;
    puts("pipe directions, byte counts, alias flags, thread wakeup and EOF verified");
    return 0;
}
