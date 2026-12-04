// Code generation checks conversions to pointers declared non-null with the
// nullability sanitizers (and the nonnull attributes with theirs): when the
// check stops the program, the Null obligation of the conversion is trapped.

// RUN: rm -rf %t
// RUN: mkdir -p %t

// RUN: %clang_cc1 -fsyntax-only %s \
// RUN:   -fsanitize=nullability-arg,nullability-assign,nullability-return,nonnull-attribute,returns-nonnull-attribute \
// RUN:   -fsanitize-trap=nullability-arg,nullability-assign,nullability-return,nonnull-attribute,returns-nonnull-attribute \
// RUN:   --ssaf-extract-summaries=UnsafetyScore --ssaf-compilation-unit-id=cu \
// RUN:   --ssaf-tu-summary-file=%t/trap.json
// RUN: clang-ssaf-format --encoding --pretty %t/trap.json -o %t/trap.pretty.json
// RUN: FileCheck %s --check-prefix=TRAP --input-file=%t/trap.pretty.json
// RUN: %clang_cc1 -fsyntax-only %s \
// RUN:   -fsanitize=nullability-arg,nullability-assign,nullability-return,nonnull-attribute,returns-nonnull-attribute \
// RUN:   -fsanitize-recover=nullability-arg,nullability-assign,nullability-return,nonnull-attribute,returns-nonnull-attribute \
// RUN:   --ssaf-extract-summaries=UnsafetyScore --ssaf-compilation-unit-id=cu \
// RUN:   --ssaf-tu-summary-file=%t/recover.json
// RUN: clang-ssaf-format --encoding --pretty %t/recover.json -o %t/recover.pretty.json
// RUN: FileCheck %s --check-prefix=RECOVER --input-file=%t/recover.pretty.json
// RUN: %clang_cc1 -fsyntax-only %s \
// RUN:   --ssaf-extract-summaries=UnsafetyScore --ssaf-compilation-unit-id=cu \
// RUN:   --ssaf-tu-summary-file=%t/none.json
// RUN: clang-ssaf-format --encoding --pretty %t/none.json -o %t/none.pretty.json
// RUN: FileCheck %s --check-prefix=NONE --input-file=%t/none.pretty.json
// Code generation emits the checks reported as trapped.
// RUN: %clang_cc1 -emit-llvm -o - %s \
// RUN:   -fsanitize=nullability-arg,nullability-assign,nullability-return,nonnull-attribute,returns-nonnull-attribute \
// RUN:   -fsanitize-trap=nullability-arg,nullability-assign,nullability-return,nonnull-attribute,returns-nonnull-attribute \
// RUN:   | FileCheck %s --check-prefix=IR

// The argument, the attribute's argument, the assignment (whose `*pp` is
// not checked) and the initialization; the cast is not checked.
// TRAP:      "by": "sanitizer",
// TRAP-NEXT: "category": "null",
// TRAP-NEXT: "column": 7,
// TRAP-NEXT: "line": 84
// TRAP:      "by": "sanitizer",
// TRAP-NEXT: "category": "null",
// TRAP-NEXT: "column": 8,
// TRAP-NEXT: "line": 85
// TRAP:      "category": "null",
// TRAP-NEXT: "column": 3,
// TRAP-NEXT: "line": 86
// TRAP:      "by": "sanitizer",
// TRAP-NEXT: "category": "null",
// TRAP-NEXT: "column": 7,
// TRAP-NEXT: "line": 86
// TRAP:      "by": "sanitizer",
// TRAP-NEXT: "category": "null",
// TRAP-NEXT: "column": 21,
// TRAP-NEXT: "line": 87
// TRAP:      "category": "null",
// TRAP-NEXT: "column": 9,
// TRAP-NEXT: "line": 88
// The return, and the attribute's return.
// TRAP:      "by": "sanitizer",
// TRAP-NEXT: "category": "null",
// TRAP-NEXT: "column": 36,
// TRAP-NEXT: "line": 90
// TRAP:      "by": "sanitizer",
// TRAP-NEXT: "category": "null",
// TRAP-NEXT: "column": 64,
// TRAP-NEXT: "line": 91

// RECOVER-NOT: "by": "sanitizer"
// NONE-NOT:    "by": "sanitizer"
// NONE-COUNT-8: "category": "null"
// NONE-NOT:    "category": "null"

// IR-LABEL: define {{.*}}@_Z11conversions{{.*}}(
// IR-COUNT-4: call void @llvm.ubsantrap(
// IR-NOT:     call void @llvm.ubsantrap(
// IR-LABEL: define {{.*}}@_Z3retPi(
// IR:         call void @llvm.ubsantrap(
// IR-LABEL: define {{.*}}@_Z7attrRetPi(
// IR:         call void @llvm.ubsantrap(

void arg(int *_Nonnull);
void attr(int *) __attribute__((nonnull));
void conversions(int *a, int *b, int *c, int *d, int *e,
                 int *_Nonnull *pp) {
  arg(a);
  attr(b);
  *pp = c;
  int *_Nonnull l = d;
  (void)(int *_Nonnull)e;
}
int *_Nonnull ret(int *p) { return p; }
__attribute__((returns_nonnull)) int *attrRet(int *p) { return p; }
