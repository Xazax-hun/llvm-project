// A translation unit with errors is extracted without crashing: a braced
// list that an error left incomplete (no constructor of an element's class
// matches) has no expression for that element.

// RUN: rm -rf %t && mkdir %t
// RUN: not %clang_cc1 -fsyntax-only -std=c++20 %s \
// RUN:   --ssaf-extract-summaries=UnsafetyScore,VirtualMethod \
// RUN:   --ssaf-compilation-unit-id=a --ssaf-tu-summary-file=%t/a.json 2>&1 \
// RUN:   | FileCheck %s
// RUN: FileCheck %s --check-prefix=SUMMARY --input-file=%t/a.json

// CHECK: error: no matching constructor for initialization of 'B'
// CHECK: error: no viable conversion from 'const char[2]' to 'B'
// CHECK: error: no matching constructor for initialization of 'B'
// CHECK: 3 errors generated.
// SUMMARY: "summary_name":"UnsafetyScore"

struct B {
  B(int);
};
struct S {
  int *_Nonnull p;
  B b;
  int q;
};
void empty() { S s{nullptr, {}, 1}; }
void converted() { S s = {nullptr, "x", 1}; }
void missing() { S s = {nullptr}; }
