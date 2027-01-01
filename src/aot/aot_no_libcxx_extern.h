#pragma once
// libc++ normally leaves std::string's members out-of-line via extern template
// declarations so they come from libc++.so. Neutralize that list for the
// interpreter-free AOT runtime so the header's inline implementations are
// instantiated directly and no libc++ runtime is needed.
#ifndef _LIBCPP___STRING_EXTERN_TEMPLATE_LISTS_H
#define _LIBCPP___STRING_EXTERN_TEMPLATE_LISTS_H
#define _LIBCPP_STRING_COMMON_EXTERN_TEMPLATE_LIST(Func, CharT)
#define _LIBCPP_STRING_V1_EXTERN_TEMPLATE_LIST(Func, CharT)
#define _LIBCPP_STRING_UNSTABLE_EXTERN_TEMPLATE_LIST(Func, CharT)

// No-exception abort paths only need to terminate. Avoid pulling libc++'s
// descriptive format strings and variadic abort helper into AOT binaries.
#define _LIBCPP_VERBOSE_ABORT(...) __builtin_trap()
#endif
