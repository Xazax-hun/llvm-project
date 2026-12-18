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

/// What the lifetime safety analysis reports and vouches for in a function:
/// the dereferences and call arguments it credits (by itself or through a
/// live `WTF::Borrow`), the uses of dangling and invalidated borrows it
/// reports, and whether the function vouches for its parameters
/// (FunctionDefinition::LifetimeVouched). See UnsafetyScoreModel.md,
/// "Lifetime safety" and "Invalidation".
///
/// The score runs the analysis itself, privately and with options of its
/// own, so that neither enabling -Wlifetime-safety nor the analysis' flags can
/// lower the charges; only the lifetime-safety credit also needs Sema to run
/// it with the warning enabled.
struct LifetimeProofs {
  /// A use of a dangling or invalidated borrow the analysis reports.
  struct Report {
    /// Where it is used: the use, the return, or (for a borrow stored into
    /// a field or a global) the borrow or the invalidation.
    SourceLocation Loc;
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
