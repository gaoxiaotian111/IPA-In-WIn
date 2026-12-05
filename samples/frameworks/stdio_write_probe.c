#include <stdio.h>
#include <stdint.h>
#include <errno.h>
#include <string.h>
#include <unistd.h>

static unsigned char output[512];
static int (*volatile flush_file)(FILE *) = fflush;
static int (*volatile close_file)(FILE *) = fclose;
static int (*volatile file_number)(FILE *) = fileno;
static int (*volatile print_file)(FILE *, const char *, ...) = fprintf;
const uint64_t StdioWriteErrors[] = {EBADF, EINVAL, EROFS, EFAULT, ENOENT, EISDIR, EACCES, EEXIST, ENOMEM};

const unsigned char *StdioWriteBuffer(void) { return output; }
uintptr_t StdioWriteOpen(const char *path, const char *mode) {
    errno = 0;
    return (uintptr_t)fopen(path, mode);
}
long long StdioWriteWrite(FILE *stream, const void *data, size_t size, size_t count) {
    errno = 0;
    return fwrite(data, size, count, stream);
}
long long StdioWriteRead(FILE *stream, size_t size, size_t count) {
    errno = 0;
    memset(output, 0x55, sizeof(output));
    return fread(output, size, count, stream);
}
long long StdioWriteSeek(FILE *stream, long long offset, int whence) {
    errno = 0;
    return fseek(stream, offset, whence);
}
long long StdioWriteTell(FILE *stream) { errno = 0; return ftell(stream); }
long long StdioWriteFlush(FILE *stream) { errno = 0; return flush_file(stream); }
long long StdioWriteClose(FILE *stream) { errno = 0; return close_file(stream); }
long long StdioWriteDescriptor(FILE *stream) { errno = 0; return file_number(stream); }
long long StdioWriteFlags(FILE *stream) { return !!feof(stream) + 2 * !!ferror(stream); }
long long StdioWriteClear(FILE *stream) { clearerr(stream); return StdioWriteFlags(stream); }
long long StdioWriteGetc(FILE *stream) { errno = 0; return __sgetc(stream); }
long long StdioWritePutc(FILE *stream, int character) { errno = 0; return __sputc(character, stream); }
long long StdioWritePuts(FILE *stream, const char *text) { errno = 0; return fputs(text, stream); }
long long StdioWritePrint(FILE *stream) { errno = 0; return print_file(stream, "record:%d|%s", 17, "ok"); }
long long StdioWriteCallback(FILE *stream, const char *data, int count) {
    errno = 0;
    return stream->_write(stream->_cookie, data, count);
}
long long StdioWriteRename(const char *source, const char *destination) { errno = 0; return rename(source, destination); }
long long StdioWriteUnlink(const char *path) { errno = 0; return unlink(path); }
long long StdioWriteCloseDescriptor(int fd) { errno = 0; return close(fd); }
long long StdioWriteErrno(void) { return errno; }
