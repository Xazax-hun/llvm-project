// An access through a view of the scored code is charged where the view
// comes from, whether it is made through the view itself, through a
// helper given the view by value, or through another accessor: each of
// direct, viaAt and viaFree costs its caller one, at the call.

// RUN: rm -rf %t && mkdir %t
// RUN: %clang_cc1 -fsyntax-only -std=c++20 %s \
// RUN:   --ssaf-extract-summaries=UnsafetyScore,VirtualMethod \
// RUN:   --ssaf-compilation-unit-id=a --ssaf-tu-summary-file=%t/a.json
// RUN: clang-ssaf-linker %t/a.json -o %t/lu.json
// RUN: clang-ssaf-analyzer %t/lu.json -o %t/wpa.json -a UnsafetyScoreResult
// RUN: clang-ssaf-unsafety-report %t/wpa.json --text --top=0 -o %t/report.txt
// RUN: FileCheck %s --input-file=%t/report.txt

// CHECK: lifetime {{.*}}3.000  (3 unsafe)
// CHECK: Top functions
// CHECK-DAG: caller [(unassigned)] {{.*}}5.000  (5 unsafe)
// CHECK-DAG: direct [(unassigned)] {{.*}}2.000  (2 unsafe)
// CHECK-DAG: viaAt [(unassigned)] {{.*}}2.000  (2 unsafe)
// CHECK-DAG: viaFree [(unassigned)] {{.*}}2.000  (2 unsafe)
// CHECK-NOT: MyView::at

struct [[gsl::Pointer]] MyView {
  int *p;
  int &operator[](unsigned i) const { return p[i]; }
  int &at(unsigned i) const { return (*this)[i]; }
};
int freeAt(MyView v, unsigned i) { return v[i]; }
int direct(MyView v) { return v[0] + v[1] + v[2]; }
int viaAt(MyView v) { return v.at(0) + v.at(1) + v.at(2); }
int viaFree(MyView v) { return freeAt(v, 0) + freeAt(v, 1) + freeAt(v, 2); }
int *heap();
int caller() { MyView v{heap()}; return direct(v) + viaAt(v) + viaFree(v); }
