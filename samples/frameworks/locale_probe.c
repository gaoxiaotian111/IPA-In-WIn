#include <ctype.h>
#include <runetype.h>
#include <locale.h>
#include <stdlib.h>
#include <errno.h>
#include <stddef.h>
#include <stdint.h>

const unsigned long ProbeLocaleLayout[] = {
    sizeof(_RuneLocale), offsetof(_RuneLocale, __invalid_rune), offsetof(_RuneLocale, __runetype),
    offsetof(_RuneLocale, __maplower), offsetof(_RuneLocale, __mapupper),
    offsetof(_RuneLocale, __runetype_ext), offsetof(_RuneLocale, __variable),
    _CTYPE_A, _CTYPE_C, _CTYPE_D, _CTYPE_G, _CTYPE_L, _CTYPE_P, _CTYPE_S, _CTYPE_U, _CTYPE_X, _CTYPE_B, _CTYPE_R
};
static uint32_t results[257][4];
const uint32_t *ProbeLocaleEvaluate(void) {
    for (int value = -1; value < 256; ++value) {
        uint32_t flags = isalnum(value) | (isalpha(value) << 1) | (isblank(value) << 2) | (iscntrl(value) << 3)
            | (isdigit(value) << 4) | (isgraph(value) << 5) | (islower(value) << 6) | (isprint(value) << 7)
            | (ispunct(value) << 8) | (isspace(value) << 9) | (isupper(value) << 10) | (isxdigit(value) << 11);
        results[value + 1][0] = flags;
        results[value + 1][1] = tolower(value);
        results[value + 1][2] = toupper(value);
        results[value + 1][3] = value >= 0 ? _DefaultRuneLocale.__runetype[value] : 0;
    }
    return &results[0][0];
}
uintptr_t ProbeLocaleCurrent(void) { return (uintptr_t)_CurrentRuneLocale; }
uintptr_t ProbeLocaleDefault(void) { return (uintptr_t)&_DefaultRuneLocale; }
int ProbeLocaleMBMax(void) { return MB_CUR_MAX; }
const char *ProbeLocaleSet(int category, const char *name) { errno = 0; return setlocale(category, name); }
int ProbeLocaleErrno(void) { return errno; }
