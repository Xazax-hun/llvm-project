// A library that checks a precondition and stops the program when it fails
// makes the obligation trapped. Its code, as configured where its headers are
// included, tells whether it does.

// RUN: rm -rf %t
// RUN: mkdir -p %t
// RUN: split-file %s %t

// RUN: %clang_cc1 -fsyntax-only -std=c++20 -isystem %t/include %t/use.cpp \
// RUN:   --ssaf-unsafety-system-root=%t/include \
// RUN:   -DCHECKED \
// RUN:   --ssaf-extract-summaries=UnsafetyScore --ssaf-compilation-unit-id=cu \
// RUN:   --ssaf-tu-summary-file=%t/hardened.json
// RUN: clang-ssaf-format --encoding --pretty %t/hardened.json -o %t/hardened.pretty.json
// RUN: FileCheck %s --check-prefix=HARDENED --input-file=%t/hardened.pretty.json

// RUN: %clang_cc1 -fsyntax-only -std=c++20 -isystem %t/include %t/use.cpp \
// RUN:   --ssaf-unsafety-system-root=%t/include \
// RUN:   --ssaf-extract-summaries=UnsafetyScore --ssaf-compilation-unit-id=cu \
// RUN:   --ssaf-tu-summary-file=%t/plain.json
// RUN: clang-ssaf-format --encoding --pretty %t/plain.json -o %t/plain.pretty.json
// RUN: FileCheck %s --check-prefix=PLAIN --input-file=%t/plain.pretty.json

// The library's own code is not scored, so the summary only has `get`.
// HARDENED:      "by": "hardening",
// HARDENED-NEXT: "category": "bounds",
// HARDENED-NEXT: "column": 59,
// HARDENED:      "usr": "c:@F@get#&$@N@std@S@vector>#I#l#"
// HARDENED-NOT:  "usr":

// PLAIN-NOT: "by":
// PLAIN:     "category": "bounds",

//--- include/vector
[[noreturn]] void __verbose_abort(const char *);
#ifdef CHECKED
#define ASSERT(c) (__builtin_expect(bool(c), 1) ? (void)0 : __verbose_abort(""))
#else
#define ASSERT(c) ((void)0)
#endif
namespace std {
template <typename T> struct vector {
  T *data;
  unsigned long size;
  T &operator[](unsigned long n) { ASSERT(n < size); return data[n]; }
};
template <typename T> vector(T *) -> vector<T>;
} // namespace std

//--- use.cpp
#include <vector>
int get(std::vector<int> &v, unsigned long i) { return v[i]; }
