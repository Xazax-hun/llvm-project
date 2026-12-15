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
// recognizes WebKit's `WTF::Borrow` and `NODELETE`, which the lifetime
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

/// WebKit requires that a raw pointer or reference to a ref-counted (or
/// CheckedPtr-capable, or RetainPtr-capable: a Core Foundation object, or an
/// Objective-C object without ARC) object is only used while something keeps
/// the object alive, and enforces it with static analyzer checkers. Each
/// policy of RawPtrRefSafetyModel (ref-counted, checked, retained) is a family
/// of checkers, and a conditional mechanism here.
///
/// Whether the checkers run is not known when compiling: WebKit runs them in a
/// separate build, and lists the files with known violations in expectations
/// files. So the mechanism is conditional, and what the checker would report
/// must be in the file of the obligation: then a report excluding the files
/// listed in the expectations needs nothing but the file of the obligation.
/// The score is an estimate: what the checkers accept is trusted to keep the
/// object alive, and what they miss is theirs to fix.
///
/// A dereference whose pointer the family considers unsafe to hold raw (not
/// `p[i]`, which reaches another object than the one `p` points to) is decided
/// by the family when either:
///  - it is the object of a member call `p->f()` or `(*p).f()` that
///    RawPtrRefCallArgsChecker checks (it would report it otherwise); or
///  - every origin of the pointer, traced as RawPtrRefCallArgsChecker traces
///    an argument, is one it accepts.
///
/// An argument of a call that RawPtrRefCallArgsChecker checks, for a
/// parameter the family considers unsafe to hold raw, is decided by the family
/// for the Lifetime obligations the callee exports for the parameter: the
/// checker would report it otherwise. The argument must then be in the file
/// of the call, not of the obligations: it is the file the checker would
/// report.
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
  /// of a family (a constructor of its smart pointers, `RefPtr(T *)`,
  /// `Ref(T &)`, `CheckedPtr(T *)`, as the checkers know them, or a call of
  /// a guardian function of the extraction configuration, \p Configured,
  /// returning one) is decided for it, whatever the argument is: wrapping
  /// it is the protection the checkers require, so they do not check it.
  /// Of the credits, it is the easiest to game, as it mirrors what the
  /// checkers do not check.
  void decideArgument(const FunctionDecl &FD, const Expr *Call, const Expr *Arg,
                      QualType ParamType, CallArgument &A,
                      bool Configured = false);

private:
  class Impl;
  std::unique_ptr<Impl> I;
};

/// \returns whether \p T is `WTF::Borrow<U>` (WebKit's wtf/Borrow.h) for a
/// class U implementing the CanBorrow protocol: U or one of its bases
/// (private ones too) derives from `WTF::CanBorrow` or declares
/// `setIsBorrowed` and `crashIfBorrowed`. While such a Borrow is alive, U
/// crashes (`RELEASE_ASSERT`, which is always on) instead of reallocating or
/// freeing what it owns, so what is borrowed through it stays valid
/// (Mechanism::WebKitBorrow): its mutators are trusted to check. It is a
/// check at run time, independent of the WebKit checkers.
bool isCheckedBorrow(QualType T);

/// \returns the declaration declaring WebKit's `NODELETE`
/// (`[[clang::annotate("webkit.nodelete")]]`) that a call \p By the lifetime
/// safety analysis reports invalidating a borrow is trusted for, if any: it
/// promises to destroy nothing, which the WebKit NoDelete checker, not run
/// when compiling, checks. The callee, or for `std::destroy_at` the
/// destructor of what it destroys, must be so declared (a redeclaration of
/// it, or a method it overrides, carries the annotation), have a body in the
/// translation unit (for the checker to check), and not free memory (a
/// builtin such as `free`, or `ownership_takes`), which it says it does.
const FunctionDecl *getNoDeleteDeclaration(const Expr &By);

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREWEBKIT_H
