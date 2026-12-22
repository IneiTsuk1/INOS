/* assert(e): if e is false, print where and abort. NDEBUG turns it off.
   No #pragma once: each include may switch it with NDEBUG. */
#undef assert
#ifdef NDEBUG
#define assert(e) ((void)0)
#else
__attribute__((noreturn)) void __assert_failed(const char *expression, const char *file,
                                               int line, const char *function);
#define assert(e) ((e) ? (void)0 : __assert_failed(#e, __FILE__, __LINE__, __func__))
#endif
#define static_assert _Static_assert
