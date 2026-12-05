// Where -Wlifetime-safety warns about uses after scope, the analysis vouches
// for the dereferences of pointers that only hold loans of local storage, in
// functions where it reports nothing: their Lifetime obligation is
// discharged by the lifetime-safety mechanism. Without the warning nothing
// is discharged.

// RUN: rm -rf %t
// RUN: mkdir -p %t

// RUN: %clang_cc1 -fsyntax-only -std=c++20 -fcxx-exceptions -fexceptions -Wlifetime-safety -verify %s \
// RUN:   --ssaf-extract-summaries=UnsafetyScore --ssaf-compilation-unit-id=cu \
// RUN:   --ssaf-tu-summary-file=%t/warned.json
// RUN: clang-ssaf-format --encoding --pretty %t/warned.json -o %t/warned.pretty.json
// RUN: FileCheck %s --check-prefixes=CHECK,WARNED --input-file=%t/warned.pretty.json
// RUN: %clang_cc1 -fsyntax-only -std=c++20 -fcxx-exceptions -fexceptions %s \
// RUN:   --ssaf-extract-summaries=UnsafetyScore --ssaf-compilation-unit-id=cu \
// RUN:   --ssaf-tu-summary-file=%t/plain.json
// RUN: clang-ssaf-format --encoding --pretty %t/plain.json -o %t/plain.pretty.json
// RUN: FileCheck %s --check-prefixes=CHECK,PLAIN --input-file=%t/plain.pretty.json
// RUN: not grep '"by": "lifetime-safety"' %t/plain.pretty.json
// Only the three dereferences checked below are discharged.
// RUN: grep -c '"by": "lifetime-safety"' %t/warned.pretty.json \
// RUN:   | FileCheck %s --check-prefix=COUNT
// COUNT: 3

int *unknown();
extern int *gp;

int live(int n, bool c) {
  int s = 0;
  for (int i = 0; i < n; ++i) {
    int x = i;
    int *p = c ? &x : &s;
    s += *p;
  }
  return s;
}

// The analysis' warning withdraws every credit of the function.
int dangling() {
  int s = 0;
  int *p = &s;
  int *r;
  {
    int y = 1;
    r = &y; // expected-warning{{local variable 'y' does not live long enough}}
  } // expected-note{{destroyed here}}
  return *p + *r; // expected-note{{later used here}}
}

// What a call returns, a global holds or `new` allocates is not local.
int notLocal() {
  int *q = unknown();
  int *h = new int(1);
  return *q + *gp + *h;
}

void mayThrow();

// When `mayThrow` throws, `p` dangles; the CFG has no exception edges.
int caught() {
  int y = 0;
  int *p = &y;
  try {
    int x = 0;
    p = &x;
    mayThrow();
    p = &y;
  } catch (...) {
  }
  return *p;
}

int inArray() { int a[2] = {}; int *p = a; p++; return *p; }
// Static storage does not end.
int staticLoan() { static int s = 0; int *p = &s; return *p; }

// The obligations are matched whole: a discharged one has a "by" key before
// its "category"; one that is not has none.

// `p` in `live` only ever holds the address of `x` or `s`.
// WARNED-DAG: "by": "lifetime-safety",{{[[:space:]]+}}"category": "lifetime",{{[[:space:]]+}}"column": 10,{{[[:space:]]+}}"line": 34{{$}}
// PLAIN-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 10,{{[[:space:]]+}}"line": 34{{$}}
// WARNED-DAG: "by": "lifetime-safety",{{[[:space:]]+}}"category": "lifetime",{{[[:space:]]+}}"column": 56,{{[[:space:]]+}}"line": 74{{$}}
// PLAIN-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 56,{{[[:space:]]+}}"line": 74{{$}}
// WARNED-DAG: "by": "lifetime-safety",{{[[:space:]]+}}"category": "lifetime",{{[[:space:]]+}}"column": 58,{{[[:space:]]+}}"line": 76{{$}}
// PLAIN-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 58,{{[[:space:]]+}}"line": 76{{$}}

// CHECK-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 10,{{[[:space:]]+}}"line": 48{{$}}
// CHECK-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 15,{{[[:space:]]+}}"line": 48{{$}}
// CHECK-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 10,{{[[:space:]]+}}"line": 55{{$}}
// CHECK-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 15,{{[[:space:]]+}}"line": 55{{$}}
// CHECK-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 21,{{[[:space:]]+}}"line": 55{{$}}
// CHECK-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 10,{{[[:space:]]+}}"line": 71{{$}}
