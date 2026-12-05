// The `lifetimebound` annotations of libc++ (`_LIBCPP_LIFETIMEBOUND`, and
// what clang infers for the standard library) are system code, trusted as
// the lifetime safety analysis trusts them. `v.data()` and `s.c_str()` borrow
// from the local container, so dereferencing what they return is credited,
// directly or through a variable holding it. The analysis sees `push_back`
// invalidate what `v.data()` returned, even without
// -Wlifetime-safety-experimental-invalidation: the report withdraws the
// credit of the function although nothing is warned about. `v[0]` returns a
// reference, whose read is no dereference.
//
// What a static container owns is not storage that does not end: any call
// (`touch()`) may change it. A view that may also hold what an unannotated
// call returns is not credited.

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

// CHECK:      lifetime                                        5.000  (5 unsafe)
// CHECK-NEXT:   discharged:lifetime-safety{{ +}}5  credit 5.000
// CHECK-NEXT:   unsafe{{ +}}5
// CHECK-NOT:  annotations

// The credited ones: in data, dataCopied, cstr, cstrDeref and localView.
// RUN: clang-ssaf-format --encoding --pretty %t/tu.json -o %t/tu.pretty.json
// RUN: FileCheck %s --check-prefix=TU --input-file=%t/tu.pretty.json
// TU-DAG: "by": "lifetime-safety",{{[[:space:]]+}}"category": "lifetime",{{[[:space:]]+}}"column": 47,{{[[:space:]]+}}"line": 47{{$}}
// TU-DAG: "by": "lifetime-safety",{{[[:space:]]+}}"category": "lifetime",{{[[:space:]]+}}"column": 72,{{[[:space:]]+}}"line": 48{{$}}
// TU-DAG: "by": "lifetime-safety",{{[[:space:]]+}}"category": "lifetime",{{[[:space:]]+}}"column": 55,{{[[:space:]]+}}"line": 55{{$}}
// TU-DAG: "by": "lifetime-safety",{{[[:space:]]+}}"category": "lifetime",{{[[:space:]]+}}"column": 49,{{[[:space:]]+}}"line": 56{{$}}
// TU-DAG: "by": "lifetime-safety",{{[[:space:]]+}}"category": "lifetime",{{[[:space:]]+}}"column": 14,{{[[:space:]]+}}"line": 79{{$}}

#include <string>
#include <string_view>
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

std::vector<int> gv;
std::string gs;
void touch();
int globalVector() { int *p = &gv[0]; touch(); return *p; }
char globalString() { const char *p = gs.c_str(); touch(); return *p; }
int staticVector() {
  static std::vector<int> sv{1};
  int *p = sv.data();
  touch();
  return *p;
}

std::string_view make();
char mixedView(bool c) {
  std::string loc = "a";
  std::string_view sv = c ? std::string_view(loc) : make();
  return sv[0];
}
char localView() {
  std::string loc = "a";
  std::string_view sv = loc;
  return sv[0];
}
