#include <stdio.h>
#include <stdarg.h>
#include <string.h>
#include <stdint.h>
#include <errno.h>

static unsigned char output[256];
static const char utf8[] = "\xe4\xb8\xad";
static int (*volatile buffer_format)(char *, size_t, const char *, ...) = snprintf;

static int format_list(char *destination, size_t size, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = vsnprintf(destination, size, format, arguments);
    va_end(arguments);
    return result;
}
static int print_list(FILE *stream, const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    int result = vfprintf(stream, format, arguments);
    va_end(arguments);
    return result;
}

const unsigned char *StdioBuffer(void) { return output; }
long long StdioStandardLayout(void) {
    return sizeof(FILE) == 152 && stdout->_file == 1 && stderr->_file == 2 && stdin->_file == 0
        && stdout->_cookie == stdout && stderr->_cookie == stderr && stdin->_cookie == stdin;
}
long long StdioFormat(long long mode) {
    memset(output, 0x55, sizeof(output));
    if (mode == 0)
        return buffer_format((char *)output, sizeof(output), "%+06d|%#08x|%.2f|%*.*s", -12, 42u, 1.25, -5, 3, "abcdef");
    if (mode == 1)
        return format_list((char *)output, 5, "%lld:%u", -1234567890123LL, 4294967295u);
    if (mode == 2)
        return buffer_format(NULL, 0, "hello:%d", 42);
    if (mode == 3)
        return buffer_format((char *)output, 1, "abc");
    if (mode == 4)
        return buffer_format((char *)output, sizeof(output), "%c:%c", 0xff, 0);
    if (mode == 5)
        return buffer_format((char *)output, sizeof(output), "%.1s", utf8);
    return -1;
}
long long StdioOutput(void) {
    int first = fprintf(stderr, "stdio:%d/%.1f\n", 7, 1.5);
    int second = print_list(stdout, "va:%s:%lld", "ok", -9LL);
    size_t blocks = fwrite("ABCD", 2, 2, stderr);
    int direct = stderr->_write(stderr->_cookie, "direct", 6);
    int character = __sputc('!', stdout);
    return first == 12 && second == 8 && blocks == 2 && direct == 6 && character == '!';
}
long long StdioInputState(void) {
    clearerr(stdin);
    int character = __sgetc(stdin);
    int eof_function = feof(stdin);
    int eof_macro = __sfeof(stdin);
    clearerr(stdin);
    int cleared = !feof(stdin) && !__sfeof(stdin);
    return character == EOF && eof_function && eof_macro && cleared;
}
long long StdioErrorState(void) {
    clearerr(stdin);
    errno = 0;
    size_t result = fwrite("x", 1, 1, stdin);
    int error_function = ferror(stdin);
    int error_macro = __sferror(stdin);
    int code = errno;
    clearerr(stdin);
    return result == 0 && error_function && error_macro && code == EBADF && !ferror(stdin) && !__sferror(stdin);
}
long long StdioUnsupported(void) {
    return buffer_format((char *)output, sizeof(output), "%a", 1.25);
}
uintptr_t StdioFileOpen(const char *path, const char *mode) { errno = 0; return (uintptr_t)fopen(path, mode); }
long long StdioFileRead(FILE *file, size_t size, size_t count) {
    memset(output, 0x55, sizeof(output));
    errno = 0;
    return fread(output, size, count, file);
}
long long StdioFileSeek(FILE *file, long long offset, int whence) { errno = 0; return fseek(file, offset, whence); }
long long StdioFileTell(FILE *file) { errno = 0; return ftell(file); }
long long StdioFileRewind(FILE *file) { errno = 0; rewind(file); return ftell(file); }
long long StdioFileClose(FILE *file) { errno = 0; return fclose(file); }
long long StdioFileFlags(FILE *file) { return !!feof(file) + 2 * !!ferror(file) + 4 * !!__sfeof(file) + 8 * !!__sferror(file); }
long long StdioFileClear(FILE *file) { clearerr(file); return StdioFileFlags(file); }
long long StdioFileDescriptor(FILE *file) { return fileno(file); }
long long StdioErrno(void) { return errno; }
long long StdioFileWrite(FILE *file) { errno = 0; return fwrite("x", 1, 1, file); }
long long StdioFileUnbuffered(FILE *file) { errno = 0; return setvbuf(file, NULL, _IONBF, 0); }
long long StdioFileCallback(FILE *file, long long operation) {
    errno = 0;
    if (operation == 0) return file->_read(file->_cookie, (char *)output, 3);
    if (operation == 1) return file->_read(file->_cookie, (char *)output, -1);
    if (operation == 2) return file->_write(file->_cookie, "x", -1);
    if (operation == 3) return __sgetc(file);
    return file->_seek(file->_cookie, 0, SEEK_SET);
}
long long StdioFortifiedOverflow(void) {
    extern int __snprintf_chk(char *, size_t, int, size_t, const char *, ...);
    return __snprintf_chk((char *)output, 16, 0, 4, "%d", 7);
}
