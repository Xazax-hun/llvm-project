// The headers of the SDK the driver compiles against, libc++ among them,
// are system code: the sysroot is a root. The driver finds the SDK through SDKROOT, which
// lit sets on Darwin.

// REQUIRES: system-darwin

// RUN: rm -rf %t && mkdir -p %t
// RUN: %clang -fsyntax-only -std=c++20 %s \
// RUN:   --ssaf-extract-summaries=UnsafetyScore --ssaf-compilation-unit-id=sdk \
// RUN:   --ssaf-tu-summary-file=%t/sdk.summary.json
// RUN: clang-ssaf-format --encoding --pretty %t/sdk.summary.json -o %t/sdk.summary.pretty.json
// RUN: FileCheck %s --input-file=%t/sdk.summary.pretty.json

// CHECK-NOT: "name": "std::
// CHECK:     "name": "user"
// CHECK-NOT: "name": "std::
// CHECK:     "translation_unit": {
// CHECK:         "kind": "sysroot",
// CHECK-NEXT:    "path": "{{.*}}.sdk"

#include <vector>

int user(std::vector<int> &v, int *p) { return v[0] + *p; }
