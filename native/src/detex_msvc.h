// detex's static inline helpers carry the GNU always_inline attribute.
// MSVC makes its own inlining decisions in this decoder target.
#define __attribute__(attributes)
