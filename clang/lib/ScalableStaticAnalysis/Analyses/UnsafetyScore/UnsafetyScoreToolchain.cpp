//===- UnsafetyScoreToolchain.cpp -----------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreToolchain.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/GlobalDecl.h"
#include "clang/AST/StmtCXX.h"
#include "clang/Basic/CodeGenOptions.h"
#include "clang/Basic/NoSanitizeList.h"
#include "clang/Basic/SourceManager.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/raw_ostream.h"

using namespace clang;
using namespace ssaf;

TrapOracle::TrapOracle(ASTContext &Ctx, const CodeGenOptions *CodeGenOpts)
    : Ctx(Ctx), Mangler(Ctx.createMangleContext()) {
  if (!CodeGenOpts)
    return;
  const LangOptions &LangOpts = Ctx.getLangOpts();
  // A check stops the program unless it recovers, or when it traps.
  Stopping = LangOpts.Sanitize.Mask & (CodeGenOpts->SanitizeTrap.Mask |
                                       ~CodeGenOpts->SanitizeRecover.Mask);
  // A handler for overflow replaces both the check and the trap, and may
  // return.
  bool OverflowHandled = !LangOpts.OverflowHandler.empty();
  if (OverflowHandled)
    Stopping &= ~SanitizerKind::SignedIntegerOverflow;
  Trapv = !OverflowHandled &&
          LangOpts.getSignedOverflowBehavior() == LangOptions::SOB_Trapping;
  // Checks may be dropped from hot code.
  if (CodeGenOpts->SanitizeSkipHotCutoffs.getAllScaled(1))
    Stopping = {};

  const SourceManager &SM = Ctx.getSourceManager();
  if (OptionalFileEntryRef Main = SM.getFileEntryRefForID(SM.getMainFileID()))
    MainFile = Main->getName().str();
}

TrapOracle::~TrapOracle() = default;

void TrapOracle::enter(const Decl *D) {
  StoppingInDecl = EnabledInDecl = {};
  Function = nullptr;
  FunctionNames.clear();
  // Deduction guides are not emitted, and cannot be mangled.
  const auto *FD = dyn_cast<FunctionDecl>(D);
  if (!FD || isa<CXXDeductionGuideDecl>(FD))
    return;
  Function = FD;
  EnabledInDecl = Ctx.getLangOpts().Sanitize.Mask;
  for (const auto *Attr : FD->specific_attrs<NoSanitizeAttr>())
    EnabledInDecl &= ~Attr->getMask();
  // Code generation drops the null checks of coroutines (see
  // CodeGenFunction::StartFunction): the coroutine passes cannot split them.
  if (isa_and_nonnull<CoroutineBodyStmt>(FD->getBody()))
    EnabledInDecl &= ~SanitizerKind::Null;
  StoppingInDecl = Stopping & EnabledInDecl;
  // The ignorelist only matters for the checks that would stop.
  if (!StoppingInDecl)
    return;

  // The names of the functions code generation emits for FD.
  llvm::SmallVector<GlobalDecl, 3> Emitted;
  if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(FD))
    Emitted = {GlobalDecl(Ctor, Ctor_Complete), GlobalDecl(Ctor, Ctor_Base)};
  else if (const auto *Dtor = dyn_cast<CXXDestructorDecl>(FD))
    Emitted = {GlobalDecl(Dtor, Dtor_Complete), GlobalDecl(Dtor, Dtor_Base),
               GlobalDecl(Dtor, Dtor_Deleting)};
  else
    Emitted = {GlobalDecl(FD)};
  for (GlobalDecl GD : Emitted) {
    std::string Name;
    if (Mangler->shouldMangleDeclName(FD)) {
      llvm::raw_string_ostream OS(Name);
      Mangler->mangleName(GD, OS);
    } else {
      Name = FD->getName().str();
    }
    // Names of entities without linkage, such as some lambdas, are numbered
    // in the order code generation emits them, so the ignorelist cannot be
    // matched against them. -ftrapv does not consult it.
    if (llvm::StringRef(Name).contains("$_")) {
      StoppingInDecl = {};
      return;
    }
    FunctionNames.push_back(std::move(Name));
  }
}

bool TrapOracle::trappedBySanitizer(SanitizerMask Kinds,
                                    SourceLocation Loc) const {
  if (!Function || (StoppingInDecl & Kinds) != Kinds)
    return false;
  // Code generation drops the check if any of the kinds is ignored in the
  // main file, the function or where the operation is written.
  const NoSanitizeList &Ignored = Ctx.getNoSanitizeList();
  if (Ignored.containsMainFile(Kinds, MainFile) ||
      Ignored.containsLocation(Kinds, Function->getLocation()) ||
      Ignored.containsLocation(Kinds, Loc))
    return false;
  for (const std::string &Name : FunctionNames)
    if (Ignored.containsFunction(Kinds, Name))
      return false;
  return true;
}

bool TrapOracle::trappedByTrapv() const {
  // When the sanitizer checks the overflow, it replaces the trap.
  return Trapv && Function &&
         !(EnabledInDecl & SanitizerKind::SignedIntegerOverflow);
}
