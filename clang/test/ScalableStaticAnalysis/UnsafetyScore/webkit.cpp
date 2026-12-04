// WebKit's checkers keep raw pointers to ref-counted (and CheckedPtr-capable)
// objects protected. Where the checkers would report a dereference, or accept
// its pointer for a reason that keeps the object alive, its Lifetime
// obligation is conditionally decided by "webkit-ref-counted" (discharged) or
// "webkit-checked" (trapped): a report knows whether the checkers run on the
// file and report nothing. Where they accept a pointer whose object may still
// be freed, nothing is recorded. Null obligations are not affected.

// RUN: rm -rf %t
// RUN: mkdir -p %t
// RUN: %clang_cc1 -fsyntax-only -std=c++20 -I %S %s \
// RUN:   --ssaf-extract-summaries=UnsafetyScore --ssaf-compilation-unit-id=cu \
// RUN:   --ssaf-tu-summary-file=%t/tu.json
// RUN: clang-ssaf-format --encoding --pretty %t/tu.json -o %t/tu.pretty.json
// RUN: FileCheck %s --input-file=%t/tu.pretty.json
// The checkers report exactly where the expected-warnings say: they are silent
// about every use below that is not decided.
// RUN: %clang_analyze_cc1 -std=c++20 -I %S \
// RUN:   -analyzer-checker=alpha.webkit.UncountedCallArgsChecker \
// RUN:   -analyzer-checker=alpha.webkit.UncountedLocalVarsChecker \
// RUN:   -analyzer-checker=alpha.webkit.UncheckedCallArgsChecker \
// RUN:   -analyzer-checker=alpha.webkit.UncheckedLocalVarsChecker -verify %s

template <typename T> struct RefPtr {
  RefPtr(T *p);
  ~RefPtr();
  T *get() const { return t; }
  T *t;
};
template <typename T> struct CheckedPtr {
  CheckedPtr(T *p);
  ~CheckedPtr();
  T *get() const { return t; }
  T *t;
};
struct Node {
  void ref() const;
  void deref() const;
  int x;
  void update();
  void take(int);
};
struct Checked {
  void incrementCheckedPtrCount() const;
  void decrementCheckedPtrCount() const;
  void update();
};
void sideEffect();
int clear(RefPtr<Node> &);
Node *getNode();
Checked *getChecked();

// Decided: a guardian in an enclosing scope, a smart pointer local variable,
// a temporary, a reported call.
int guarded() {
  RefPtr<Node> protector = getNode();
  {
    Node *n = protector.get();
    sideEffect();
    return n->x;
  }
}
void local() {
  RefPtr<Node> p = getNode();
  p.get()->update();
}
void temporary() { RefPtr<Node>(getNode()).get()->update(); }
void reported() { getNode()->update(); } // expected-warning{{Function argument 'getNode()' (parameter 'this' to 'Node::update') is a raw pointer}}
void checked() {
  CheckedPtr<Checked> c = getChecked();
  c.get()->update();
}
void suppressed() { [[clang::suppress]] getNode()->update(); }

// Not decided, though the checkers are silent: `clear` frees the object, the
// callee may reset the member, and `clear` resets the guardian through a
// reference. The callers protect the parameter: it is exported to them.
void resetByArgument() {
  RefPtr<Node> p = getNode();
  p.get()->take(clear(p));
}
struct Holder {
  RefPtr<Node> m;
  void call() { m.get()->update(); }
};
void parameter(Node *n) { n->update(); }
int aliasedGuardian() {
  RefPtr<Node> protector = getNode();
  RefPtr<Node> &alias = protector;
  {
    Node *n = protector.get();
    clear(alias);
    return n->x;
  }
}

// Not decided: the guardian is declared in another file, which an
// expectations file could exclude on its own.
int guardianInOtherFile() {
#include "Inputs/webkit-guardian.inc"
  {
    Node *n = includedProtector.get();
    sideEffect();
    return n->x;
  }
}

// Decided.
// CHECK-DAG: "category": "lifetime",{{[[:space:]]+}}"column": 13,{{[[:space:]]+}}"if": {{{[[:space:]]+}}"webkit-ref-counted": "discharged"{{[[:space:]]+}}},{{[[:space:]]+}}"line": 60{{$}}
// CHECK-DAG: "category": "lifetime",{{[[:space:]]+}}"column": 10,{{[[:space:]]+}}"if": {{{[[:space:]]+}}"webkit-ref-counted": "discharged"{{[[:space:]]+}}},{{[[:space:]]+}}"line": 65{{$}}
// CHECK-DAG: "category": "lifetime",{{[[:space:]]+}}"column": 49,{{[[:space:]]+}}"if": {{{[[:space:]]+}}"webkit-ref-counted": "discharged"{{[[:space:]]+}}},{{[[:space:]]+}}"line": 67{{$}}
// CHECK-DAG: "category": "lifetime",{{[[:space:]]+}}"column": 28,{{[[:space:]]+}}"if": {{{[[:space:]]+}}"webkit-ref-counted": "discharged"{{[[:space:]]+}}},{{[[:space:]]+}}"line": 68{{$}}
// CHECK-DAG: "category": "lifetime",{{[[:space:]]+}}"column": 10,{{[[:space:]]+}}"if": {{{[[:space:]]+}}"webkit-checked": "trapped"{{[[:space:]]+}}},{{[[:space:]]+}}"line": 71{{$}}
// CHECK-DAG: "category": "lifetime",{{[[:space:]]+}}"column": 50,{{[[:space:]]+}}"if": {{{[[:space:]]+}}"webkit-ref-counted": "suppressed"{{[[:space:]]+}}},{{[[:space:]]+}}"line": 73{{$}}
// Not decided.
// CHECK-DAG: {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 10,{{[[:space:]]+}}"line": 80{{$}}
// CHECK-DAG: {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 24,{{[[:space:]]+}}"line": 84{{$}}
// CHECK-DAG: {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 13,{{[[:space:]]+}}"line": 93{{$}}
// CHECK-DAG: {{[{][[:space:]]+("category": "lifetime"|"categories": \[([[:space:]]*"[a-z-]+",)*[[:space:]]*"lifetime"(,[[:space:]]*"[a-z-]+")*[[:space:]]*\]),}}{{[[:space:]]+}}"column": 13,{{[[:space:]]+}}{{("file": [0-9]+,[[:space:]]+)?}}"line": 104{{$}}
// Exported; `update` may end the object, so what the callers know about
// its lifetime does not decide it.
// CHECK-DAG: {{[{][[:space:]]+}}"by": "exported",{{[[:space:]]+}}"category": "lifetime",{{[[:space:]]+}}"column": 28,{{[[:space:]]+}}"export": "opaque",{{[[:space:]]+}}"line": 86,{{[[:space:]]+}}"param": 0{{$}}
