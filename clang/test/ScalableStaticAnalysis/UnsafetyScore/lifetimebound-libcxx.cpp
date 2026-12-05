// The `lifetimebound` annotations of libc++ (`_LIBCPP_LIFETIMEBOUND`) are
// system code: trusted unchecked, and listed. `v.data()` and `s.c_str()`
// borrow from the local container, so dereferencing what they return is
// credited; through a variable holding it, without relying on the callee.
// The analysis reports the use after `push_back` invalidates it. `v[0]`
// returns a reference, whose read is no dereference.

// REQUIRES: system-darwin

// RUN: rm -rf %t && mkdir -p %t
// RUN: %clang -fsyntax-only -std=c++20 -Wlifetime-safety %s \
// RUN:   --ssaf-extract-summaries=UnsafetyScore,VirtualMethod \
// RUN:   --ssaf-compilation-unit-id=libcxx --ssaf-tu-summary-file=%t/tu.json
// RUN: clang-ssaf-linker %t/tu.json -o %t/lu.json
// RUN: clang-ssaf-analyzer %t/lu.json -o %t/wpa.json -a UnsafetyScoreResult
// RUN: echo "version: 1" > %t/config.yaml
// RUN: clang-ssaf-unsafety-report %t/wpa.json --config %t/config.yaml \
// RUN:   --format=text -o %t/report.txt
// RUN: FileCheck %s --input-file=%t/report.txt

// CHECK:      lifetime                                        1.000  (1 unsafe)
// CHECK-NEXT:   discharged:lifetime-safety{{ +}}1  credit 1.000
// CHECK-NEXT:   discharged:lifetimebound{{ +}}3  credit 3.000
// CHECK-NEXT:   unsafe{{ +}}1
// CHECK:      Trusted annotations
// CHECK-NEXT:   lifetimebound std::vector::data at {{.*}}: unchecked (outside the link unit), 1.000 points (1 obligation)
// CHECK-NEXT:   lifetimebound std::basic_string::c_str at {{.*}}: unchecked (outside the link unit), 2.000 points (2 obligations)

#include <string>
#include <vector>

int index() { std::vector<int> v{1, 2}; return v[0]; }
int data() { std::vector<int> v{1, 2}; return *v.data(); }
int dataCopied() { std::vector<int> v{1, 2}; int *p = v.data(); return *p; }
int invalidated() {
  std::vector<int> v{1, 2};
  int *p = v.data();
  v.push_back(3);
  return *p;
}
char cstr() { std::string s = "hi"; return s.c_str()[0]; }
char cstrDeref() { std::string s = "hi"; return *s.c_str(); }
