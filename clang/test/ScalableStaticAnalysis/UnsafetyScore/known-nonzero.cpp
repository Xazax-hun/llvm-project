// A division whose divisor, a local variable or parameter, is checked against
// zero on every path before it, with nothing changing it in between, is
// discharged (known-nonzero); INT_MIN / -1 stays an overflow obligation. The
// mechanism survives the summary file and is reported.

// RUN: rm -rf %t
// RUN: mkdir -p %t
// RUN: %clang_cc1 -fsyntax-only -std=c++20 %s \
// RUN:   --ssaf-extract-summaries=UnsafetyScore --ssaf-compilation-unit-id=cu \
// RUN:   --ssaf-tu-summary-file=%t/tu.json
// RUN: clang-ssaf-linker %t/tu.json -o %t/lu.json
// RUN: clang-ssaf-analyzer %t/lu.json -a UnsafetyScoreResult -o %t/wpa.json
// RUN: clang-ssaf-unsafety-report %t/wpa.json --text -o %t/report.txt
// RUN: FileCheck %s --input-file=%t/report.txt

// CHECK:      div-by-zero{{ +}}1.000  (1 unsafe)
// CHECK-NEXT:   discharged:known-nonzero{{ +}}3  credit 3.000
// CHECK-NEXT:   unsafe{{ +}}1
// CHECK-NEXT: overflow{{ +}}6.000  (6 unsafe)

int checked(int a, int b) { return b != 0 ? a / b : 0; }

int early(int a, int b) {
  if (!b)
    return 0;
  return a % b;
}

int loop(int a, int b) {
  int r = 0;
  while (b > 0) {
    r += a / b;
    b = b - 1;
  }
  return r;
}

int unchecked(int a, int b) { return a / b; }
