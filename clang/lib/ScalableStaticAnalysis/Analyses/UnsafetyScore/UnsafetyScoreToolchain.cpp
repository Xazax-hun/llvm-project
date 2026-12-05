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
#include "clang/Basic/CodeGenOptions.h"
#include "clang/Basic/NoSanitizeList.h"
#include "clang/Basic/SourceManager.h"

using namespace clang;
using namespace ssaf;

TrapOracle::TrapOracle(ASTContext &Ctx, const CodeGenOptions *CodeGenOpts)
    : Ctx(Ctx) {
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

  const SourceManager &SM = Ctx.getSourceManager();
  if (OptionalFileEntryRef Main = SM.getFileEntryRefForID(SM.getMainFileID()))
    MainFile = Main->getName().str();
}

TrapOracle::~TrapOracle() = default;

void TrapOracle::enter(const Decl *D) {
  StoppingInDecl = EnabledInDecl = {};
  Function = dyn_cast<FunctionDecl>(D);
  if (!Function)
    return;
  EnabledInDecl = Ctx.getLangOpts().Sanitize.Mask;
  for (const auto *Attr : Function->specific_attrs<NoSanitizeAttr>())
    EnabledInDecl &= ~Attr->getMask();
  StoppingInDecl = Stopping & EnabledInDecl;
}

bool TrapOracle::trappedBySanitizer(SanitizerMask Kinds,
                                    SourceLocation Loc) const {
  if (!Function || (StoppingInDecl & Kinds) != Kinds)
    return false;
  // The check is dropped if any of the kinds is ignored in the main file,
  // where the function is or where the operation is written.
  const NoSanitizeList &Ignored = Ctx.getNoSanitizeList();
  return !Ignored.containsMainFile(Kinds, MainFile) &&
         !Ignored.containsLocation(Kinds, Function->getLocation()) &&
         !Ignored.containsLocation(Kinds, Loc);
}

bool TrapOracle::trappedByTrapv() const {
  // When the sanitizer checks the overflow, it replaces the trap.
  return Trapv && Function &&
         !(EnabledInDecl & SanitizerKind::SignedIntegerOverflow);
}
