// The compilation decides whether a check stops the program: a sanitizer
// that traps or does not recover makes the obligation trapped.

// RUN: rm -rf %t
// RUN: mkdir -p %t

// RUN: %clang_cc1 -fsyntax-only %s -fsanitize=signed-integer-overflow,null \
// RUN:   -fsanitize-trap=signed-integer-overflow,null \
// RUN:   --ssaf-extract-summaries=UnsafetyScore --ssaf-compilation-unit-id=cu \
// RUN:   --ssaf-tu-summary-file=%t/trap.json
// RUN: clang-ssaf-format --encoding --pretty %t/trap.json -o %t/trap.pretty.json
// RUN: FileCheck %s --check-prefix=TRAP --input-file=%t/trap.pretty.json
// RUN: %clang_cc1 -fsyntax-only %s -fsanitize=signed-integer-overflow,null \
// RUN:   -fsanitize-recover=signed-integer-overflow,null \
// RUN:   --ssaf-extract-summaries=UnsafetyScore --ssaf-compilation-unit-id=cu \
// RUN:   --ssaf-tu-summary-file=%t/recover.json
// RUN: clang-ssaf-format --encoding --pretty %t/recover.json -o %t/recover.pretty.json
// RUN: FileCheck %s --check-prefix=RECOVER --input-file=%t/recover.pretty.json
// Code generation emits the checks reported as trapped, and only those.
// RUN: %clang_cc1 -emit-llvm -o - %s -fsanitize=signed-integer-overflow,null \
// RUN:   -fsanitize-trap=signed-integer-overflow,null | FileCheck %s --check-prefix=IR

// TRAP:      "by": "sanitizer",
// TRAP-NEXT: "category": "overflow",
// TRAP-NEXT: "column": 27,
// TRAP:      "by": "sanitizer",
// TRAP-NEXT: "category": "null",
// TRAP-NEXT: "column": 27,
// TRAP:      "category": "null",
// TRAP-NEXT: "column": 32,
// TRAP-NEXT: "line": 45

// RECOVER-NOT: "by": "sanitizer"

// IR-LABEL: define {{.*}}@_Z3addi(
// IR:         call void @llvm.ubsantrap(
// IR-LABEL: define {{.*}}@_Z4loadPi(
// IR:         call void @llvm.ubsantrap(
// IR-LABEL: define {{.*}}@_Z9incrementPj(
// IR-NOT:     call void @llvm.ubsantrap(
// IR:         ret void

int add(int i) { return i + 1; }
int load(int *p) { return *p; }
void increment(unsigned *p) { (*p)++; }

// Deduction guides are not emitted; looking up their names must not crash.
template <typename T> struct Wrapper { Wrapper(T); };
Wrapper(long) -> Wrapper<long>;
