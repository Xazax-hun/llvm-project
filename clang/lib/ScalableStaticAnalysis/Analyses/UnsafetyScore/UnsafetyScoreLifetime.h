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
// callee exports for them. It also finds the uses of dangling and invalidated
// borrows the analysis reports, which are charged, and what a `WTF::Borrow`
// keeps valid. It tells whether the analysis checks the `noescape`
// annotations of a definition, which the score only trusts if it does.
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

/// What the analysis reports and vouches for in a function.
///
/// The score does not prove anything about lifetimes itself: it asks the
/// analysis what it already computed, and credits what it would warn about
/// if it were wrong. That is an estimate, meant to reward enabling the
/// analysis, fixing what it reports and annotating what it needs, not a
/// proof.
///
/// The score runs the analysis itself, privately (it reports nothing), with
/// options of its own, whatever the warnings and the analysis' flags
/// (-lifetime-safety-max-cfg-blocks, -fno-lifetime-safety-c), so that
/// neither enabling -Wlifetime-safety nor those flags can lower the charges
/// (canRun). It runs it on a function where it may credit something (see
/// below), or where it may report something (ReportableFinder): one that has
/// a temporary, uses a variable of automatic storage (a parameter too) other
/// than by loading or assigning its value (its address taken, a reference
/// bound to it, a member called on it, a capture by reference...), or
/// contains what the analysis takes to invalidate (a `delete`, a mutating
/// member of a standard container, a destructor call, `std::destroy_at`, a
/// call freeing memory). Not on a function larger than MaxCFGBlocks blocks,
/// a cap on the cost of huge (often generated) functions, not an option:
/// those are neither charged what it would report nor credited.
///
/// One exception: -flifetime-safety-inference (cc1, experimental) adds
/// implicit `lifetimebound` attributes to the functions the analysis
/// infers them for, which then propagate loans into what calls of them
/// return, so enabling it with the warnings may raise the score.
///
/// Every use of a dangling or invalidated borrow the analysis reports is one
/// more Lifetime obligation of the function (Reports), however many borrows
/// of it are reported: a pointer, a reference, a view or an iterator used
/// once what it borrows is out of scope or returned, or into an owner used
/// after a call that may reallocate or clear it, or after it is reset or
/// destroyed. The analysis reports the first use of each, and a borrow
/// stored into a field or a global once (at the borrow or the invalidation).
/// What it only suspects is not charged (nor credited): a borrow of
/// something moved from (the "could be a false positive" warnings), and a
/// local of `main` stored into a global (which dangles after `main`
/// returns).
///
/// A dereference (or an access through a view, see getAccessedView in
/// UnsafetyScoreLibrary.h) is credited when:
///  - Sema runs the analysis on the function too (semaAnalyzes), and
///    -Wlifetime-safety-use-after-scope is enabled at the function, which is
///    not larger than -lifetime-safety-max-cfg-blocks (Sema skips those);
///  - the function has no control flow the CFG does not model: no `try`
///    (including function-try-blocks) or `__try`, no indirect `goto` or `asm
///    goto`, no call to a `returns_twice` function such as `setjmp`, and it
///    is not a coroutine;
///  - the analysis reports no dangling or invalidated borrow anywhere in the
///    function, but those a call of a function declared `NODELETE`
///    invalidates (which are trusted, Report::NoDelete). Any other report
///    withdraws every lifetime credit of the function: that is simpler than
///    finding what it is about, and rewards fixing it;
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
/// A dereference or an argument is credited by a Borrow
/// (Mechanism::WebKitBorrow) when the conditions on the function above hold,
/// but that no warning need be enabled (a Borrow is checked at run time),
/// and every loan its value holds (and the sources it flows from, as above)
/// borrows a live `WTF::Borrow` of a class implementing CanBorrow
/// (isCheckedBorrow): a local variable, or a temporary (`borrow(x)`), its
/// accessors being `lifetimebound`. The analysis reports a use once the
/// Borrow ends; the class crashes rather than reallocating or freeing what
/// it owns while it is borrowed.
struct LifetimeProofs {
  /// A use of a dangling or invalidated borrow the analysis reports.
  struct Report {
    /// Where it is used: the use, the return, or (for a borrow stored into
    /// a field or a global) the borrow or the invalidation.
    SourceLocation Loc;
    /// For an invalidation by a call of a function declared `NODELETE`
    /// (getNoDeleteDeclaration), which is trusted: the declaration that
    /// carries the annotation; only if every borrow reported used there is
    /// so invalidated.
    const FunctionDecl *NoDelete = nullptr;
    /// Whether every borrow reported used there is invalidated: one that
    /// dangles makes it a dangling use (ReportedUse orders Dangling last).
    bool Invalidated = false;
    /// The expression used there, for a use after the scope or an
    /// invalidation, if every borrow reported there is used by it.
    const Expr *Used = nullptr;
  };

  llvm::DenseSet<const Expr *> Dereferences;
  llvm::DenseSet<const Expr *> Arguments;
  /// The dereferences (by site) and arguments credited by a Borrow.
  llvm::DenseSet<const Expr *> BorrowedDereferences;
  llvm::DenseSet<const Expr *> BorrowedArguments;
  std::vector<Report> Reports;
  bool Vouches = false;
};

class LifetimeSafetyModel {
public:
  explicit LifetimeSafetyModel(ASTContext &Ctx) : Ctx(Ctx) {}

  /// \returns the dereferences among \p Sites (each a site and the pointer,
  /// or view, it dereferences) in the body of \p FD whose Lifetime
  /// obligation is credited, the arguments of calls among \p Arguments that
  /// are, whether \p FD vouches for its parameters, and the uses of
  /// dangling and invalidated borrows the analysis reports. The analysis
  /// runs at most once per function, whether or not Sema runs it, and not at
  /// all where nothing it reports could matter.
  const LifetimeProofs &findProven(const FunctionDecl &FD,
                                   const DereferenceSites &Sites,
                                   llvm::ArrayRef<const Expr *> Arguments);

  /// \returns why the `noescape` of the parameter \p P of the definition
  /// \p FD is not trusted, or nothing if it is: "disabled" if Sema does not
  /// run the analysis on \p FD or -Wlifetime-safety-noescape is ignored at
  /// \p FD (where Sema decides to check) or at \p P (where it warns);
  /// "fired" if the analysis reports \p P; "not analyzed" if it does not run
  /// (no CFG, or too large): nothing checked \p P then. The analysis runs at
  /// most once per function for this, with Sema's options, apart from
  /// findProven's run. The warning only sees a parameter escape through a
  /// return, into a field, a global or the object (`this`).
  std::optional<llvm::StringRef> whyNoEscapeUntrusted(const FunctionDecl &FD,
                                                      const ParmVarDecl &P);

  /// The largest CFG (in blocks) the score runs the analysis on, whatever
  /// -lifetime-safety-max-cfg-blocks (which Sema obeys, and has no limit by
  /// default): a cap on the cost of huge, often generated, functions. A few
  /// thousand blocks is far more than hand-written functions have.
  static constexpr unsigned MaxCFGBlocks = 5000;

private:
  /// \returns whether the score runs the analysis on \p FD, if anything it
  /// reports may matter: \p FD has a body that is not dependent, nor
  /// defaulted or implicit (Sema analyzes those of a defaulted function
  /// with its class's default member initializers); the translation unit
  /// has no error that stops compilation; it is not Objective-C, which Sema
  /// does not analyze either. In C too, whatever -fno-lifetime-safety-c.
  bool canRun(const FunctionDecl &FD) const;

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
