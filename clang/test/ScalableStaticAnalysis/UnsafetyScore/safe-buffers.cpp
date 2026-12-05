// The C++ Safe Buffers model charges the operations it considers unsafe that
// are not charged otherwise, such as calls to unsafe libc functions. An
// opt-out region suppresses the warnings, but changes nothing in the score.

// RUN: rm -rf %t
// RUN: mkdir -p %t

// RUN: %clang_cc1 -fsyntax-only -std=c++20 -Wunsafe-buffer-usage -verify %s \
// RUN:   --ssaf-extract-summaries=UnsafetyScore --ssaf-compilation-unit-id=cu \
// RUN:   --ssaf-tu-summary-file=%t/warned.json
// RUN: clang-ssaf-format --encoding --pretty %t/warned.json -o %t/warned.pretty.json
// RUN: FileCheck %s --input-file=%t/warned.pretty.json
// RUN: %clang_cc1 -fsyntax-only -std=c++20 %s \
// RUN:   --ssaf-extract-summaries=UnsafetyScore --ssaf-compilation-unit-id=cu \
// RUN:   --ssaf-tu-summary-file=%t/plain.json
// RUN: clang-ssaf-format --encoding --pretty %t/plain.json -o %t/plain.pretty.json
// Without the warning, the summary is the same: whether the warning is
// enabled, and whether it is suppressed, does not change what is charged; the
// obligations in the opt-out region stay unsafe.
// RUN: diff %t/warned.pretty.json %t/plain.pretty.json

void *memcpy(void *, const void *, unsigned long);
#define COPY(d, s) memcpy(d, s, 1)
#pragma clang unsafe_buffer_usage begin
#define COPY_IN_REGION(d, s) memcpy(d, s, 1)
#pragma clang unsafe_buffer_usage end

void f(char *d, const char *s, int i) {
#pragma clang unsafe_buffer_usage begin
  memcpy(d, s, 1);
  d[i] = 0;
  COPY(d, s);
#pragma clang unsafe_buffer_usage end
  memcpy(d, s, 1); // expected-warning{{function 'memcpy' is unsafe}}
  // The region the macro is expanded in counts, as for the warning.
  COPY_IN_REGION(d, s); // expected-warning{{function 'memcpy' is unsafe}}
}

// The obligations of `f`, sorted by location (after its calls of `memcpy`,
// which is declared here, not in a system header, and defined nowhere: what
// it may do with its arguments is recorded for the whole-program step).
// CHECK:       "obligations": [
// CHECK:       "category": "bounds",
// CHECK-NEXT:  "column": 3,
// CHECK-NEXT:  "line": 30
// CHECK:       "category": "null",
// CHECK:       "category": "lifetime",
// CHECK-NEXT:  "column": 6,
// CHECK-NEXT:  "export": "opaque",
// CHECK-NEXT:  "line": 31
// CHECK:       "category": "bounds",
// CHECK-NEXT:  "column": 6,
// CHECK-NEXT:  "line": 31
// CHECK:       "category": "bounds",
// CHECK-NEXT:  "column": 3,
// CHECK-NEXT:  "expansion": "{{[0-9a-f]+}}",
// CHECK-NEXT:  "line": 32
// CHECK-NOT:   "by"
// CHECK:       "category": "bounds",
// CHECK-NEXT:  "column": 3,
// CHECK-NEXT:  "line": 34
// CHECK-NOT:   "by"
// CHECK:       "category": "bounds",
// CHECK-NEXT:  "column": 3,
// CHECK-NEXT:  "expansion": "{{[0-9a-f]+}}",
// CHECK-NEXT:  "line": 36
// CHECK-NOT:   "category"
// CHECK:       "usr": "c:@F@f#*C#*1C#I#"
