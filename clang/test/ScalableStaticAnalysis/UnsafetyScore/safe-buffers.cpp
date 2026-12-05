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

// The obligations of `f`: what `d[i]` exports (counted), then the others,
// sorted by location (after its calls of `memcpy`, which is declared here,
// not in a system header, and defined nowhere: what it may do with its
// arguments is recorded for the whole-program step).
// CHECK:       "ec": [
// CHECK-NEXT:    {
// CHECK-NEXT:      "bounds": 1,
// CHECK-NEXT:      "lifetime-opaque": 1,
// CHECK-NEXT:      "p": 0
// CHECK:       "o": [
// CHECK:       "c": 3,
// CHECK-NEXT:  "k": "bounds",
// CHECK-NEXT:  "l": 30
// CHECK:       "c": 6,
// CHECK-NEXT:  "k": "null",
// CHECK-NEXT:  "l": 31
// CHECK:       "c": 3,
// CHECK-NEXT:  "e": "{{[0-9a-f]+}}",
// CHECK-NEXT:  "k": "bounds",
// CHECK-NEXT:  "l": 32
// CHECK-NOT:   "by"
// CHECK:       "c": 3,
// CHECK-NEXT:  "k": "bounds",
// CHECK-NEXT:  "l": 34
// CHECK-NOT:   "by"
// CHECK:       "c": 3,
// CHECK-NEXT:  "e": "{{[0-9a-f]+}}",
// CHECK-NEXT:  "k": "bounds",
// CHECK-NEXT:  "l": 36
// CHECK-NOT:   "k"
// CHECK:       "usr": "c:@F@f#*C#*1C#I#"
