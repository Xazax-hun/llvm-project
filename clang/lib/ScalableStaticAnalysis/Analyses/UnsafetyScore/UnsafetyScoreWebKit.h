//===- UnsafetyScoreWebKit.h ------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Finds the dereferences whose Lifetime obligation WebKit's SaferCpp rules
// would decide, if the WebKit static analyzer checkers enforcing them run on
// the file and report nothing in it, and likewise the call arguments, which
// decide the Lifetime obligations the callee exports for them.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREWEBKIT_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREWEBKIT_H

#include "clang/AST/Type.h"
#include <memory>

namespace clang {
class ASTContext;
class Expr;
class FunctionDecl;

namespace ssaf {
struct CallArgument;
struct Obligation;
class SystemRoots;

/// A dereference with a Lifetime obligation.
struct Dereference {
  /// The dereference: `*p`, `p->m` or `p->*m`.
  const Expr *Site;
  /// The pointer it dereferences.
  const Expr *Pointer;
  /// The full-expression containing it.
  const Expr *FullExpression;
  /// The member call it is the object of, as in `p->f()` or `(*p).f()`; for
  /// an argument, the call or construction it is passed to.
  const Expr *Call;
};

/// WebKit requires that a raw pointer or reference to a ref-counted (or
/// CheckedPtr-capable) object is only used while something keeps the object
/// alive, and enforces it with static analyzer checkers. Each policy of
/// RawPtrRefSafetyModel (ref-counted, checked) is a family of checkers, and a
/// conditional mechanism here.
///
/// Whether the checkers run is not known when compiling: WebKit runs them in a
/// separate build, and lists the files with known violations in expectations
/// files. So the mechanism is conditional, and every location a verdict
/// relies on (the dereference, the call the checker would report, the
/// declarations, values and guardians of the local variables it goes through)
/// must be in the file of the obligation: then a report excluding the files
/// listed in the expectations needs nothing but the file of the obligation.
///
/// A dereference whose pointer the family considers unsafe to hold raw (not
/// `p[i]`, which reaches another object than the one `p` points to) is decided
/// by the family when either:
///  - it is the object of a member call `p->f()` or `(*p).f()` that
///    RawPtrRefCallArgsChecker checks, and the checker would report it; or
///  - every origin of the pointer, traced as RawPtrRefCallArgsChecker traces
///    an argument, is one it accepts and that keeps the object alive while it
///    is used, which the checkers alone do not show:
///     - a temporary smart pointer, which lives until the end of the
///       full-expression;
///     - an immortal object, or a const global smart pointer;
///     - a null pointer;
///     - a smart pointer local variable of the function, which nothing may
///       reach but its name (no reference is bound to it, its address is not
///       taken, no lambda or block captures it by reference), when nothing
///       but trivial code (in the sense of TrivialFunctionAnalysis) may run
///       between taking the raw pointer and the dereference: the arguments of
///       the call, and the other operands of the full-expression, are
///       trivial. The callee, given the object, cannot reach the variable;
///     - another smart pointer whose storage is valid as far as other
///       obligations show (a member through `this` or a dereference, an
///       element, a global), when the whole full-expression is trivial and
///       the dereference is not the object of a call: otherwise the callee
///       may reset it, which the checkers do not report for `m.get()->f()`;
///     - a raw pointer local variable of the function that is only loaded and
///       plainly assigned, whose initializer and every assigned value are
///       traced as RawPtrRefLocalVarsChecker traces them, and are null, an
///       immortal object, or a smart pointer local variable that is the
///       variable's guardian: declared in an enclosing scope, unmutated in
///       the variable's scope, and reachable by its name only.
///   Parameters and `this` are not origins it decides: they are protected by
///   the callers, where the arguments are checked.
///
/// An argument of a call that RawPtrRefCallArgsChecker checks, for a
/// parameter the family considers unsafe to hold raw, is decided by the family
/// for the Lifetime obligations the callee exports for the parameter when the
/// checker would report it, or every origin of the argument is one it
/// accepts and that keeps the object alive during the call, as for the
/// object of a member call above. The locations it relies on must then be in
/// the file of the call, not of the obligations: it is the file the checker
/// would report.
///
/// The obligation is recorded as suppressed instead if `[[clang::suppress]]`
/// (WebKit's SUPPRESS_* macros) covers the dereference or another location
/// the verdict relies on, outside system code (\p Roots).
class SaferCppModel {
public:
  SaferCppModel(ASTContext &Ctx, const SystemRoots &Roots);
  ~SaferCppModel();

  /// Records in \p O, the Lifetime obligation of \p D in the body of \p FD,
  /// what each WebKit family would decide.
  void decide(const FunctionDecl &FD, const Dereference &D, Obligation &O);

  /// Records in \p A what each WebKit family would decide about the argument
  /// \p Arg, for a parameter of type \p ParamType, of the call or
  /// construction \p Call in the full-expression \p FullExpression in the
  /// body of \p FD.
  void decideArgument(const FunctionDecl &FD, const Expr *Call, const Expr *Arg,
                      QualType ParamType, const Expr *FullExpression,
                      CallArgument &A);

private:
  class Impl;
  std::unique_ptr<Impl> I;
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREWEBKIT_H
