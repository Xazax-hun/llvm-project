// Where -Wlifetime-safety warns about uses after scope, the analysis vouches
// for the dereferences of local pointers that only hold addresses of local
// storage that has not ended: their Lifetime obligation is discharged by the
// lifetime-safety mechanism. Without the warning nothing is discharged.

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
// Only the two dereferences checked below are discharged.
// RUN: grep -c '"by": "lifetime-safety"' %t/warned.pretty.json \
// RUN:   | FileCheck %s --check-prefix=COUNT
// COUNT: 2

int *unknown();

int f(int n, bool c) {
  int s = 0;
  for (int i = 0; i < n; ++i) {
    int x = i;
    int *p = c ? &x : &s;
    s += *p;
  }
  int *q = c ? &s : unknown();
  s += *q;
  int *r;
  {
    int y = 1;
    r = &y; // expected-warning{{local variable 'y' does not live long enough}}
  } // expected-note{{destroyed here}}
  return s + *r; // expected-note{{later used here}}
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

struct T { ~T(); int m; };
void end(T &t);

// `end` may end `t`.
int ended() { T t; T *p = &t; end(t); return p->m; }

// Moving a pointer leaves its object, unless it moves within an array.
int moved() { int x = 0; int *p = &x; p++; return *p; }
int inArray() { int a[2] = {}; int *p = a; p++; return *p; }

// The obligations are matched whole: a discharged one has a "by" key before
// its "category"; one that is not has none.

// `p` in `f` only ever holds the address of `x` or `s`, both alive where it
// is dereferenced.
// WARNED-DAG: "by": "lifetime-safety",{{[[:space:]]+}}"category": "lifetime",{{[[:space:]]+}}"column": 10,{{[[:space:]]+}}"line": 32{{$}}
// PLAIN-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 10,{{[[:space:]]+}}"line": 32{{$}}
// WARNED-DAG: "by": "lifetime-safety",{{[[:space:]]+}}"category": "lifetime",{{[[:space:]]+}}"column": 56,{{[[:space:]]+}}"line": 69{{$}}
// PLAIN-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 56,{{[[:space:]]+}}"line": 69{{$}}

// `q` may hold what `unknown` returns, which the analysis does not track.
// CHECK-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 8,{{[[:space:]]+}}"line": 35{{$}}
// `r` dangles, as the analysis warns.
// CHECK-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 14,{{[[:space:]]+}}"line": 41{{$}}
// CHECK-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 10,{{[[:space:]]+}}"line": 58{{$}}
// CHECK-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 47,{{[[:space:]]+}}"line": 65{{$}}
// CHECK-DAG:  {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 51,{{[[:space:]]+}}"line": 68{{$}}
