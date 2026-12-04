// The headers of the SDK the driver compiles against, libc++ among them,
// are system code: the sysroot is a root, identified by the canonical name
// and version of the SDK. The driver finds the SDK through SDKROOT, which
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
// CHECK:         "identity": "{{[a-z]+[0-9.]+[a-z.]*}} {{[0-9.]+}}",
// CHECK-NEXT:    "kind": "sysroot",
// CHECK-NEXT:    "path": "{{.*}}.sdk"

#include <vector>

int user(std::vector<int> &v, int *p) { return v[0] + *p; }
