//===- LifetimeSafety.cpp - C++ Lifetime Safety Analysis -*--------- C++-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the main LifetimeSafetyAnalysis class, which coordinates
// the various components (fact generation, loan propagation, live origins
// analysis, and checking) to detect lifetime safety violations in C++ code.
//
//===----------------------------------------------------------------------===//
#include "clang/Analysis/Analyses/LifetimeSafety/LifetimeSafety.h"
#include "clang/AST/Decl.h"
#include "clang/AST/Expr.h"
#include "clang/AST/Type.h"
#include "clang/Analysis/Analyses/LifetimeSafety/Checker.h"
#include "clang/Analysis/Analyses/LifetimeSafety/Facts.h"
#include "clang/Analysis/Analyses/LifetimeSafety/FactsGenerator.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LifetimeStats.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LiveOrigins.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LoanPropagation.h"
#include "clang/Analysis/Analyses/LifetimeSafety/Origins.h"
#include "clang/Analysis/AnalysisDeclContext.h"
#include "clang/Analysis/CFG.h"
#include "clang/Basic/DiagnosticSema.h"
#include "clang/Basic/LangOptions.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/TimeProfiler.h"
#include <memory>

namespace clang::lifetimes {
namespace internal {

#ifndef NDEBUG
static void DebugOnlyFunction(AnalysisDeclContext &AC, const CFG &Cfg,
                              FactManager &FactMgr,
                              const LoanPropagationAnalysis *LPA) {
  std::string Name;
  if (const Decl *D = AC.getDecl()) {
    if (const auto *ND = dyn_cast<NamedDecl>(D))
      Name = ND->getQualifiedNameAsString();
  };
  DEBUG_WITH_TYPE(Name.c_str(), AC.getDecl()->dumpColor());
  DEBUG_WITH_TYPE(Name.c_str(), Cfg.dump(AC.getASTContext().getLangOpts(),
                                         /*ShowColors=*/true));
  DEBUG_WITH_TYPE(Name.c_str(), FactMgr.dump(Cfg, AC, LPA));
}
#endif

LifetimeSafetyAnalysis::LifetimeSafetyAnalysis(
    AnalysisDeclContext &AC, LifetimeSafetySemaHelper *SemaHelper,
    const LifetimeSafetyOpts &LSOpts)
    : AC(AC), SemaHelper(SemaHelper), LSOpts(LSOpts) {}

void LifetimeSafetyAnalysis::run() {
  llvm::TimeTraceScope TimeProfile("LifetimeSafetyAnalysis");

  const CFG &Cfg = *AC.getCFG();
  if (LSOpts.MaxCFGBlocks > 0 && Cfg.getNumBlockIDs() > LSOpts.MaxCFGBlocks) {
    DEBUG_WITH_TYPE(
        "LifetimeSafety", std::string FuncName = "<unknown>";
        if (const Decl *D = AC.getDecl()) if (const auto *ND =
                                                  dyn_cast<NamedDecl>(D))
            FuncName = ND->getQualifiedNameAsString();
        llvm::dbgs() << "LifetimeSafety: Skipping function " << FuncName
                     << "due to large CFG: " << Cfg.getNumBlockIDs()
                     << " blocks (threshold: " << LSOpts.MaxCFGBlocks << ")\n");
    return;
  }

  FactMgr = std::make_unique<FactManager>(AC, Cfg, Allocator);

  FactsGenerator FactGen(*FactMgr, AC, LSOpts);
  FactGen.run();

  /// TODO(opt): Consider optimizing individual blocks before running the
  /// dataflow analysis.
  /// 1. Expression Origins: These are assigned once and read at most once,
  ///    forming simple chains. These chains can be compressed into a single
  ///    assignment.
  /// 2. Block-Local Loans: Origins of expressions are never read by other
  ///    blocks; only Decls are visible.  Therefore, loans in a block that
  ///    never reach an Origin associated with a Decl can be safely dropped by
  ///    the analysis.
  /// 3. Collapse ExpireFacts belonging to same source location into a single
  ///    Fact.
  LoanPropagation = std::make_unique<LoanPropagationAnalysis>(
      Cfg, AC, *FactMgr, Factory.OriginMapFactory, Factory.LoanSetFactory);

  LiveOrigins = std::make_unique<LiveOriginsAnalysis>(
      Cfg, AC, *FactMgr, Factory.LivenessMapFactory);

  MovedLoans = std::make_unique<MovedLoansAnalysis>(
      Cfg, AC, *FactMgr, *LoanPropagation, *LiveOrigins, FactMgr->getLoanMgr(),
      Factory.MovedLoansMapFactory);

  runLifetimeChecker(*LoanPropagation, *MovedLoans, *LiveOrigins, *FactMgr, AC,
                     SemaHelper, LSOpts);

  DEBUG_WITH_TYPE("PrintCFG", Cfg.dump(AC.getASTContext().getLangOpts(),
                                       /*ShowColors=*/true));

  DEBUG_WITH_TYPE("LifetimeFacts",
                  FactMgr->dump(Cfg, AC, LoanPropagation.get()));

  // Debug print facts for a specific function using
  // -debug-only=EnableFilterByFunctionName,YourFunctionNameFoo
  DEBUG_WITH_TYPE("EnableFilterByFunctionName",
                  DebugOnlyFunction(AC, Cfg, *FactMgr, LoanPropagation.get()));
  DEBUG_WITH_TYPE("LiveOrigins",
                  LiveOrigins->dump(llvm::dbgs(), FactMgr->getTestPoints()));
}

void collectLifetimeStats(AnalysisDeclContext &AC, OriginManager &OM,
                          LifetimeSafetyStats &Stats) {
  Stmt *FunctionBody = AC.getBody();
  if (FunctionBody == nullptr)
    return;
  OM.collectMissingOrigins(*FunctionBody, Stats);
}
} // namespace internal

void runLifetimeSafetyAnalysis(AnalysisDeclContext &AC,
                               LifetimeSafetySemaHelper *SemaHelper,
                               const LifetimeSafetyOpts &LSOpts,
                               LifetimeSafetyStats &Stats, bool CollectStats) {
  internal::LifetimeSafetyAnalysis Analysis(AC, SemaHelper, LSOpts);
  Analysis.run();
  // FIXME: run() skips functions with large CFGs, which have no fact manager
  // (getFactManager() asserts hasRun(), and dereferences null otherwise).
  if (CollectStats)
    collectLifetimeStats(AC, Analysis.getFactManager().getOriginMgr(), Stats);
}

static bool ShouldCheckSafety(const DiagnosticsEngine &Diags, const Decl *D) {
  constexpr unsigned DiagIDs[] = {
      diag::warn_lifetime_safety_use_after_scope,
      diag::warn_lifetime_safety_use_after_scope_moved,
      diag::warn_lifetime_safety_use_after_free,
      diag::warn_lifetime_safety_return_stack_addr,
      diag::warn_lifetime_safety_return_stack_addr_moved,
      diag::warn_lifetime_safety_invalidation,
      diag::warn_lifetime_safety_dangling_field,
      diag::warn_lifetime_safety_dangling_field_moved,
      diag::warn_lifetime_safety_dangling_field_lambda_capture,
      diag::warn_lifetime_safety_dangling_global,
      diag::warn_lifetime_safety_dangling_global_moved,
      diag::warn_lifetime_safety_dangling_global_in_main,
      diag::warn_lifetime_safety_invalidated_field,
      diag::warn_lifetime_safety_invalidated_global};
  for (unsigned DiagID : DiagIDs)
    if (!Diags.isIgnored(DiagID, D->getBeginLoc()))
      return true;
  return false;
}

static bool ShouldCheckNoescapeViolations(const DiagnosticsEngine &Diags,
                                          const Decl *D) {
  return !Diags.isIgnored(diag::warn_lifetime_safety_noescape_escapes,
                          D->getBeginLoc());
}

static bool ShouldCheckLifetimeboundViolations(const DiagnosticsEngine &Diags,
                                               const Decl *D) {
  return !Diags.isIgnored(diag::warn_lifetime_safety_lifetimebound_violation,
                          D->getBeginLoc());
}

static bool ShouldCheckCaptureByViolations(const DiagnosticsEngine &Diags,
                                           const Decl *D) {
  return !Diags.isIgnored(diag::warn_lifetime_safety_capture_by_violation,
                          D->getBeginLoc());
}

static bool ShouldCheckMisplacedLifetimebound(const DiagnosticsEngine &Diags,
                                              const Decl *D) {
  constexpr unsigned DiagIDs[] = {
      diag::warn_lifetime_safety_cross_tu_misplaced_lifetimebound,
      diag::warn_lifetime_safety_intra_tu_misplaced_lifetimebound};
  for (unsigned DiagID : DiagIDs)
    if (!Diags.isIgnored(DiagID, D->getBeginLoc()))
      return true;
  return false;
}

static bool ShouldCheckInapplicableLifetimebound(const DiagnosticsEngine &Diags,
                                                 const Decl *D) {
  return !Diags.isIgnored(diag::warn_lifetime_safety_inapplicable_lifetimebound,
                          D->getBeginLoc());
}

static bool ShouldCheckFieldOriginEscape(const DiagnosticsEngine &Diags,
                                         const Decl *D) {
  return !Diags.isIgnored(diag::warn_lifetime_safety_field_origin_escape,
                          D->getBeginLoc());
}

static bool ShouldCheckDestructorUses(const DiagnosticsEngine &Diags,
                                      const Decl *D) {
  constexpr unsigned DiagIDs[] = {
      diag::warn_lifetime_safety_destructor_use_after_scope,
      diag::warn_lifetime_safety_destructor_use_after_invalidation};
  for (unsigned DiagID : DiagIDs)
    if (!Diags.isIgnored(DiagID, D->getBeginLoc()))
      return true;
  return false;
}

static bool ShouldSuggestLifetimeAnnotations(const DiagnosticsEngine &Diags,
                                             const Decl *D) {
  constexpr unsigned DiagIDs[] = {
      diag::warn_lifetime_safety_intra_tu_param_suggestion,
      diag::warn_lifetime_safety_cross_tu_param_suggestion,
      diag::warn_lifetime_safety_intra_tu_ctor_param_suggestion,
      diag::warn_lifetime_safety_cross_tu_ctor_param_suggestion,
      diag::warn_lifetime_safety_intra_tu_this_suggestion,
      diag::warn_lifetime_safety_cross_tu_this_suggestion};
  for (unsigned DiagID : DiagIDs)
    if (!Diags.isIgnored(DiagID, D->getBeginLoc()))
      return true;
  return false;
}

bool isLifetimeSafetyEnabled(const DiagnosticsEngine &Diags,
                             const LangOptions &LangOpts, const Decl *D) {
  // TODO: Enable ObjectiveC later when we know it's stable enough.
  if (LangOpts.ObjC)
    return false;

  // TODO: Default this flag to on in the future.
  if (!LangOpts.CPlusPlus && !LangOpts.EnableLifetimeSafetyInC)
    return false;

  // Translation-unit mode: whole-program analysis runs once on TU.
  // Individual function analysis is disabled when TU mode is enabled.
  if (LangOpts.EnableLifetimeSafetyTUAnalysis)
    return isa<TranslationUnitDecl>(D);

  // Per-function mode: analysis runs on each function/method individually.
  // Skip TU-level calls when per-function mode is enabled.
  if (isa<TranslationUnitDecl>(D))
    return false;

  // Enable per-function mode via debug flag or specific diagnostics.
  if (LangOpts.DebugRunLifetimeSafety)
    return true;

  return ShouldCheckSafety(Diags, D) ||
         ShouldCheckNoescapeViolations(Diags, D) ||
         ShouldCheckLifetimeboundViolations(Diags, D) ||
         ShouldCheckCaptureByViolations(Diags, D) ||
         ShouldCheckMisplacedLifetimebound(Diags, D) ||
         ShouldCheckInapplicableLifetimebound(Diags, D) ||
         ShouldCheckFieldOriginEscape(Diags, D) ||
         ShouldCheckDestructorUses(Diags, D) ||
         ShouldSuggestLifetimeAnnotations(Diags, D);
}

LifetimeSafetyOpts getLifetimeSafetyOpts(const DiagnosticsEngine &Diags,
                                         const LangOptions &LangOpts,
                                         const Decl *D) {
  LifetimeSafetyOpts LSOpts;
  LSOpts.MaxCFGBlocks = LangOpts.LifetimeSafetyMaxCFGBlocks;
  LSOpts.SuggestAnnotations = ShouldSuggestLifetimeAnnotations(Diags, D);
  LSOpts.CheckNoescapeViolations = ShouldCheckNoescapeViolations(Diags, D);
  LSOpts.CheckLifetimeboundViolations =
      ShouldCheckLifetimeboundViolations(Diags, D);
  LSOpts.CheckMisplacedLifetimebound =
      ShouldCheckMisplacedLifetimebound(Diags, D);
  LSOpts.CheckInapplicableLifetimebound =
      ShouldCheckInapplicableLifetimebound(Diags, D);
  LSOpts.CheckFieldOriginEscape = ShouldCheckFieldOriginEscape(Diags, D);
  LSOpts.CheckDestructorUses = ShouldCheckDestructorUses(Diags, D);
  LSOpts.CheckCaptureByViolations = ShouldCheckCaptureByViolations(Diags, D);
  return LSOpts;
}

void setLifetimeSafetyCFGBuildOptions(CFG::BuildOptions &Options) {
  Options.PruneTriviallyFalseEdges = true;
  Options.AddLifetime = true;
  Options.AddParameterLifetimes = true;
  Options.AddInitializers = true;
  Options.AddCXXDefaultInitExprInCtors = true;
  Options.setAllAlwaysAdd();
}
} // namespace clang::lifetimes
