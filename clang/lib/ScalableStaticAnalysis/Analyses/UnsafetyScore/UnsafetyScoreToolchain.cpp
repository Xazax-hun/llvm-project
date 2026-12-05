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
#include "clang/Basic/CodeGenOptions.h"
#include "clang/Basic/NoSanitizeList.h"
#include "clang/Basic/SourceManager.h"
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
  Function = dyn_cast<FunctionDecl>(D);
  if (!Function)
    return;
  EnabledInDecl = Ctx.getLangOpts().Sanitize.Mask;
  for (const auto *Attr : Function->specific_attrs<NoSanitizeAttr>())
    EnabledInDecl &= ~Attr->getMask();
  StoppingInDecl = Stopping & EnabledInDecl;
  // The ignorelist's `fun:` entries name the emitted function; the complete
  // variant stands for every variant of a constructor or destructor.
  FunctionName.clear();
  if (!StoppingInDecl || isa<CXXDeductionGuideDecl>(Function))
    return;
  GlobalDecl GD;
  if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(Function))
    GD = GlobalDecl(Ctor, Ctor_Complete);
  else if (const auto *Dtor = dyn_cast<CXXDestructorDecl>(Function))
    GD = GlobalDecl(Dtor, Dtor_Complete);
  else
    GD = GlobalDecl(Function);
  llvm::raw_string_ostream OS(FunctionName);
  if (Mangler->shouldMangleDeclName(Function))
    Mangler->mangleName(GD, OS);
  else
    OS << Function->getName();
}

bool TrapOracle::trappedBySanitizer(SanitizerMask Kinds,
                                    SourceLocation Loc) const {
  if (!Function || (StoppingInDecl & Kinds) != Kinds)
    return false;
  // The check is dropped if any of the kinds is ignored in the main file,
  // the function, where the function is or where the operation is written.
  const NoSanitizeList &Ignored = Ctx.getNoSanitizeList();
  return !Ignored.containsMainFile(Kinds, MainFile) &&
         !Ignored.containsFunction(Kinds, FunctionName) &&
         !Ignored.containsLocation(Kinds, Function->getLocation()) &&
         !Ignored.containsLocation(Kinds, Loc);
}

bool TrapOracle::trappedByTrapv() const {
  // When the sanitizer checks the overflow, it replaces the trap.
  return Trapv && Function &&
         !(EnabledInDecl & SanitizerKind::SignedIntegerOverflow);
}
