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
// callee exports for them. It also tells whether the analysis checks the
// `noescape` and `lifetimebound` annotations of a definition, which the score
// only trusts if it does.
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
///    function. Any such warning withdraws every lifetime credit of the
///    function, which is simpler than finding what it is about and rewards
///    fixing it;
///  - the origin of the pointer (or of what the view views) where the
///    dereference evaluates it holds at least one loan, and every loan it
///    holds is of storage the analysis models the end of: a variable of the
///    function's own automatic storage (or a part of it, or what an owner of
///    it owns), a temporary, or a variable of static storage, which does not
///    end.
///
/// The analysis' loan sets are may-sets over what it models: a value it does
/// not model (the result of an unannotated call, a load through another
/// pointer) contributes no loan. A pointer holding no loan is therefore not
/// credited, but one that holds some loans and also a value the analysis
/// does not model may be. Nor does the analysis see every way an object may
/// be ended or changed behind its back (through aliases it does not follow).
/// The score accepts both: it is an estimate that trends the right way.
///
/// The analysis propagates the loans of the arguments of a call for
/// `lifetimebound` parameters (or of its object, for a method declared
/// `lifetimebound`, including clang's inference for the standard library)
/// into its result, so what such a call returns is credited when those
/// arguments are. A dereference of the result of such a call itself names
/// the callee (LifetimeProofs::Trusting), so the whole-program step trusts it
/// only if the analysis checks its annotations (checkLifetimeBound) where it
/// is defined. A dereference of a variable holding such a result is credited
/// without naming the callee.
///
/// An argument of a call is credited likewise, where the call evaluates it:
/// it decides the Lifetime obligations the callee exports for it.
struct LifetimeProofs {
  llvm::DenseSet<const Expr *> Dereferences;
  llvm::DenseSet<const Expr *> Arguments;
  /// For each credited dereference of the result of a call whose callee
  /// takes the result to borrow from `lifetimebound` arguments, that callee.
  llvm::DenseMap<const Expr *, const FunctionDecl *> Trusting;
};

class LifetimeSafetyModel {
public:
  explicit LifetimeSafetyModel(ASTContext &Ctx) : Ctx(Ctx) {}

  /// \returns the dereferences among \p Sites (each a site and the pointer,
  /// or view, it dereferences) in the body of \p FD whose Lifetime
  /// obligation is credited, and the arguments among \p Arguments (each a
  /// call or construction and an argument of it) that are. The analysis runs
  /// at most once per function, and not at all if Sema does not run it.
  const LifetimeProofs &
  findProven(const FunctionDecl &FD, const DereferenceSites &Sites,
             llvm::ArrayRef<std::pair<const Expr *, const Expr *>> Arguments);

  /// \returns how -Wlifetime-safety-noescape checks the parameter \p P of
  /// the definition \p FD declared `noescape`, as Sema runs the analysis:
  /// Disabled if Sema does not run it on \p FD or the warning is ignored at
  /// \p FD (where Sema decides to check) or at \p P (where it warns);
  /// NotAnalyzed if the analysis does not run (no CFG, or too large);
  /// Fired if it reports \p P; Checked otherwise. The analysis runs at most
  /// once per function, for this and findProven, if findProven runs it
  /// first. The warning only sees a parameter escape through a return, into
  /// a field, a global or the object (`this`).
  AnnotationCheck checkNoEscape(const FunctionDecl &FD, const ParmVarDecl &P);

  /// \returns how the analysis checks the `lifetimebound` annotation of the
  /// definition \p FD on \p Annotated, a parameter of it or, for the
  /// implicit object parameter, \p FD itself, written at \p AttrLoc. No
  /// warning checks that the result only borrows from such parameters, so
  /// the warnings that check what they can must all be enabled and silent:
  /// -Wlifetime-safety-lifetimebound-violation (the annotated parameter is
  /// returned), -Wlifetime-safety-suggestions (no other parameter, nor the
  /// object, is returned unannotated) and -Wlifetime-safety-return-stack-addr
  /// (no local storage is). Disabled if Sema does not run the analysis on
  /// \p FD or one of them is ignored at \p FD (where Sema decides to
  /// check), or the first at \p AttrLoc (where it warns); NotAnalyzed if the
  /// analysis does not run; Fired if one of them reports anything about
  /// \p Annotated or \p FD; Checked otherwise. What the result borrows from
  /// a call it returns the result of, or from what the analysis does not
  /// model (a global, what a parameter points to), is not seen; nor is a
  /// result that is the annotated parameter on some paths and something
  /// else on others (a global, what `new` allocates, an unannotated field
  /// or call): only an unannotated parameter or local storage returned is
  /// reported.
  AnnotationCheck checkLifetimeBound(const FunctionDecl &FD,
                                     const Decl &Annotated,
                                     SourceLocation AttrLoc);

private:
  /// What the analysis reported about the annotations of a function.
  struct AnnotationReports {
    /// The parameters it reports escaping despite `noescape`.
    llvm::DenseSet<const ParmVarDecl *> NoEscapeViolations;
    /// The parameters (or methods, for the implicit object parameter) whose
    /// `lifetimebound` it could not verify.
    llvm::DenseSet<const Decl *> LifetimeBoundViolations;
    /// Whether it suggests `lifetimebound` for something the function
    /// returns, or reports it returning the address of local storage.
    bool ReturnsUnannotated = false;
  };

  /// \returns whether Sema runs the analysis on \p FD.
  bool semaAnalyzes(const FunctionDecl &FD) const;

  /// \returns what the analysis reports about the annotations of \p FD,
  /// running it if findProven did not; none if it does not run.
  const std::optional<AnnotationReports> &
  getAnnotationReports(const FunctionDecl &FD);

  ASTContext &Ctx;
  llvm::DenseMap<const FunctionDecl *, LifetimeProofs> Proven;
  /// What the analysis reports about annotations, for each function it ran
  /// on or could not run on (none then).
  llvm::DenseMap<const FunctionDecl *, std::optional<AnnotationReports>>
      Annotations;
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORELIFETIME_H
