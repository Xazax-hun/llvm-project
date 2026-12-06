// An owner class (`[[gsl::Owner]]`) is trusted not to dereference its own
// libc++ `std::unique_ptr` and `std::shared_ptr` fields when they are null,
// as it is for its raw pointer fields: the Null obligations of `*u`, `u->`
// and `a[i]` are discharged by the owner invariant and listed with the
// class. The Bounds obligation of `a[i]` stays, a null check wins, and the
// fields of other objects are not credited. A field the member function
// resets is trusted all the same; one it assigns `std::make_unique` is known
// to be non-null.

// REQUIRES: system-darwin

// RUN: rm -rf %t && mkdir -p %t
// RUN: %clang -fsyntax-only -std=c++20 %s \
// RUN:   --ssaf-extract-summaries=UnsafetyScore,VirtualMethod \
// RUN:   --ssaf-compilation-unit-id=libcxx --ssaf-tu-summary-file=%t/tu.json
// RUN: clang-ssaf-linker %t/tu.json -o %t/lu.json
// RUN: clang-ssaf-analyzer %t/lu.json -o %t/wpa.json -a UnsafetyScoreResult
// RUN: echo "version: 1" > %t/config.yaml
// RUN: clang-ssaf-unsafety-report %t/wpa.json --config %t/config.yaml \
// RUN:   --format=text -o %t/report.txt
// RUN: FileCheck %s --input-file=%t/report.txt

// `*u`, `u->`, `s->`, `a[i]` and `u->` after `u.reset()`; `b.u->` costs.
// CHECK:      bounds                                          1.000  (1 unsafe)
// CHECK-NEXT:   unsafe{{ +}}1
// CHECK:      null                                            1.000  (1 unsafe)
// CHECK-NEXT:   discharged:known-non-null{{ +}}2  credit 2.000
// CHECK-NEXT:   discharged:owner-invariant{{ +}}5  credit 5.000
// CHECK-NEXT:   unsafe{{ +}}1
// CHECK:      Owner invariants (trusted)
// CHECK-NEXT:   Box                                             5.000  (5 discharged)
// CHECK-NEXT:     defined at {{.*}}owner-invariant-libcxx.cpp:[[@LINE+9]]:23

#include <memory>

struct S {
  int v;
  void f() {}
};

struct [[gsl::Owner]] Box {
  std::unique_ptr<S> u;
  std::shared_ptr<S> s;
  std::unique_ptr<int[]> a;
  int deref() const { return (*u).v; }
  void call() {
    u->f();
    s->f();
  }
  int index(int i) { return a[i]; }
  int checked() { return u ? u->v : 0; }
  int ofOther(const Box &b) { return b.u->v; }
  int afterReset() {
    u.reset();
    return u->v;
  }
  int refilled() {
    u = std::make_unique<S>();
    return u->v;
  }
};

int use(Box &b) {
  return b.deref() + b.index(0) + b.checked() + b.ofOther(b) + b.afterReset() +
         b.refilled();
}
