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
// decide the Lifetime obligations the callee exports for them. Also
// recognizes WebKit's `WTF::Borrow`, which the lifetime
// safety model uses (UnsafetyScoreLifetime.h).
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

/// A dereference with a Lifetime obligation.
struct Dereference {
  /// The dereference: `*p`, `p->m` or `p->*m`.
  const Expr *Site;
  /// The pointer it dereferences.
  const Expr *Pointer;
  /// The member call it is the object of, as in `p->f()` or `(*p).f()`.
  const Expr *Call;
};

/// WebKit's SaferCpp rules: a raw pointer or reference to a ref-counted (or
/// CheckedPtr-capable, or RetainPtr-capable) object is only used while
/// something keeps it alive, enforced by static analyzer checkers. Each policy
/// of RawPtrRefSafetyModel is a family of checkers, and a conditional
/// mechanism here: WebKit runs the checkers in a separate build and lists the
/// files with known violations in expectations files, so what the checker
/// would report must be in the file of the obligation (for an argument, of
/// the call). See UnsafetyScoreModel.md, `webkit-ref-counted`.
///
/// A dereference (not `p[i]`, which reaches another object) is decided when
/// it is the object of a member call RawPtrRefCallArgsChecker checks, or every
/// origin of the pointer, traced as that checker traces an argument, is one
/// it accepts. An argument of a call the checker checks is decided for the
/// Lifetime obligations the callee exports for it.
class SaferCppModel {
public:
  explicit SaferCppModel(ASTContext &Ctx);
  ~SaferCppModel();

  /// Records in \p O, the Lifetime obligation of \p D in the body of \p FD,
  /// what each WebKit family would decide.
  void decide(const FunctionDecl &FD, const Dereference &D, Obligation &O);

  /// Records in \p A what each WebKit family would decide about the argument
  /// \p Arg, for a parameter of type \p ParamType, of the call or
  /// construction \p Call in the body of \p FD. The argument of a guardian
  /// of a family (a constructor of its smart pointers, or a guardian function
  /// of the extraction configuration, \p Configured) is decided for it,
  /// whatever it is: wrapping it is the protection the checkers require, so
  /// they do not check it.
  void decideArgument(const FunctionDecl &FD, const Expr *Call, const Expr *Arg,
                      QualType ParamType, CallArgument &A,
                      bool Configured = false);

private:
  class Impl;
  std::unique_ptr<Impl> I;
};

/// \returns whether \p T is `WTF::Borrow<U>` for a class U implementing the
/// CanBorrow protocol, as the WebKit checkers tell (isBorrowType,
/// isBorrowable) (Mechanism::WebKitBorrow).
bool isCheckedBorrow(QualType T);

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREWEBKIT_H
