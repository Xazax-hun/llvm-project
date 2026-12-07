//===- UnsafetyScoreLifetime.h ----------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Finds the dereferences whose Lifetime obligation clang's lifetime safety
// analysis (-Wlifetime-safety) vouches for, so it is discharged, and the call
// arguments it vouches for, which discharge the Lifetime obligations the
// callee exports for them. It also finds the uses of invalidated borrows the
// analysis reports, which are charged, and what a `WTF::Borrow` keeps valid.
// It tells whether the analysis checks the `noescape` annotations of a
// definition, which the score only trusts if it does.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORELIFETIME_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORELIFETIME_H

#include "UnsafetyScoreNonNull.h"
#include "clang/Basic/SourceLocation.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include <optional>
#include <utility>
#include <vector>

namespace clang {
class ASTContext;
class Decl;
class Expr;
class FunctionDecl;
class ParmVarDecl;

namespace ssaf {

/// What the analysis vouches for in a function.
///
/// The score does not prove anything about lifetimes itself: it asks the
/// analysis what it already computed, and credits what it would warn about
/// if it were wrong. That is an estimate, meant to reward enabling the
/// analysis, fixing what it reports and annotating what it needs, not a
/// proof. A dereference (or an access through a view, see getAccessedView in
/// UnsafetyScoreLibrary.h) is credited when:
///  - Sema runs the analysis on the function, the analysis ran (it skips
///    large CFGs), and -Wlifetime-safety-use-after-scope is enabled at the
///    function;
///  - the function has no control flow the CFG does not model: no `try`
///    (including function-try-blocks) or `__try`, no indirect `goto` or `asm
///    goto`, no call to a `returns_twice` function such as `setjmp`, and it
///    is not a coroutine;
///  - the analysis reports no dangling or invalidated borrow anywhere in the
///    function. Any such report withdraws every lifetime credit of the
///    function, even if its warning is ignored (as the invalidation warnings
///    are unless enabled on their own): that is simpler than finding what it
///    is about, and rewards fixing it;
///  - the origin of the pointer (or of what the view views) where the
///    dereference evaluates it holds at least one loan, and every loan it
///    holds is of storage the analysis models the end of: a variable of the
///    function's own automatic storage (or a part of it, or what an owner of
///    it owns), a temporary, or a variable of static storage (or an element
///    of one that is an array), which does not end. What an owner of static
///    storage owns is not: any call may change it;
///  - every value that flows into that origin, directly or through other
///    origins (anywhere in the function, not only on the paths reaching the
///    dereference), holds a loan where it flows, or is a null pointer
///    constant. A value the analysis does not model (the result of an
///    unannotated call, a load through another pointer) holds none, so a
///    pointer that may hold one next to the loans of locals is not credited.
///
/// The analysis does not see every way an object may be ended or changed
/// behind its back (through aliases it does not follow, by a call given it
/// by reference or a lambda capturing it). The score accepts that: it is an
/// estimate that trends the right way.
///
/// The analysis propagates the loans of the arguments of a call for
/// `lifetimebound` parameters (or of its object, for a method declared
/// `lifetimebound`, including clang's inference for the standard library)
/// into its result, so what such a call returns is credited when those
/// arguments are, relying on nothing the score records: what the callee
/// declares is trusted as the analysis trusts it.
///
/// An argument of a call is credited likewise, where the call evaluates it:
/// it decides the Lifetime obligations the callee exports for it.
///
/// The function itself vouches for its parameters (Vouches) when the
/// conditions on the function above hold: then what the analysis of its
/// callers credits of their arguments decides the Lifetime obligations it
/// exports for them (FunctionDefinition::LifetimeVouched).
///
/// Every use of an invalidated borrow the analysis reports (a pointer, a
/// reference, a view or an iterator into an owner used after a call that may
/// reallocate or clear it, or after it is reset or destroyed) is one more
/// Lifetime obligation of the function (Invalidations), wherever Sema runs
/// the analysis, whatever else holds: enabling the analysis reveals them, as
/// it reveals warnings.
///
/// A dereference, an argument or a reported use is credited by a Borrow
/// (Mechanism::WebKitBorrow) when the conditions on the function above hold
/// but that the analysis may report invalidations (not dangling borrows),
/// and every loan its value holds (and the sources it flows from, as above)
/// borrows a live `WTF::Borrow` of a class implementing CanBorrow
/// (isCheckedBorrow): a local variable, or a temporary (`borrow(x)`), its
/// accessors being `lifetimebound`. The analysis warns if the Borrow ends
/// before the use; the class crashes rather than being destroyed or ending
/// what it owns while it is borrowed.
struct LifetimeProofs {
  /// A use of an invalidated borrow the analysis reports.
  struct Invalidation {
    /// Where it is used: the use, or (for a borrow invalidated before it is
    /// stored into a field or a global) the invalidation.
    SourceLocation Loc;
    /// What invalidated it: a call, or a `delete`.
    const Expr *By;
    /// Whether it is credited by a Borrow.
    bool Borrowed = false;
  };

  llvm::DenseSet<const Expr *> Dereferences;
  llvm::DenseSet<const Expr *> Arguments;
  /// The dereferences (by site) and arguments credited by a Borrow.
  llvm::DenseSet<const Expr *> BorrowedDereferences;
  llvm::DenseSet<const Expr *> BorrowedArguments;
  std::vector<Invalidation> Invalidations;
  bool Vouches = false;
};

class LifetimeSafetyModel {
public:
  explicit LifetimeSafetyModel(ASTContext &Ctx) : Ctx(Ctx) {}

  /// \returns the dereferences among \p Sites (each a site and the pointer,
  /// or view, it dereferences) in the body of \p FD whose Lifetime
  /// obligation is credited, the arguments of calls among \p Arguments that
  /// are, whether \p FD vouches for its parameters, and the invalidations the
  /// analysis reports. The analysis runs at most once per function, and not
  /// at all if Sema does not run it.
  const LifetimeProofs &findProven(const FunctionDecl &FD,
                                   const DereferenceSites &Sites,
                                   llvm::ArrayRef<const Expr *> Arguments);

  /// \returns why the `noescape` of the parameter \p P of the definition
  /// \p FD is not trusted, or nothing if it is: "disabled" if Sema does not
  /// run the analysis on \p FD or -Wlifetime-safety-noescape is ignored at
  /// \p FD (where Sema decides to check) or at \p P (where it warns);
  /// "fired" if the analysis reports \p P; "not analyzed" if it does not run
  /// (no CFG, or too large): nothing checked \p P then. The analysis runs at
  /// most once per
  /// function, for this and findProven, if findProven runs it first. The
  /// warning only sees a parameter escape through a return, into a field, a
  /// global or the object (`this`).
  std::optional<llvm::StringRef> whyNoEscapeUntrusted(const FunctionDecl &FD,
                                                      const ParmVarDecl &P);

private:
  /// \returns whether Sema runs the analysis on \p FD.
  bool semaAnalyzes(const FunctionDecl &FD) const;

  ASTContext &Ctx;
  llvm::DenseMap<const FunctionDecl *, LifetimeProofs> Proven;
  /// The parameters the analysis reports escaping despite `noescape`, for
  /// each function it ran on, or could not run on (nothing then).
  llvm::DenseMap<const FunctionDecl *,
                 std::optional<llvm::DenseSet<const ParmVarDecl *>>>
      NoEscapeViolations;
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORELIFETIME_H
