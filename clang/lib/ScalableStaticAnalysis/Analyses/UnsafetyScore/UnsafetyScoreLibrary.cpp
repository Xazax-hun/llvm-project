//===- UnsafetyScoreLibrary.cpp -------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreLibrary.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/StmtCXX.h"
#include "clang/Basic/Builtins.h"
#include "clang/Basic/SourceManager.h"
#include "llvm/ADT/StringSwitch.h"

using namespace clang;
using namespace ssaf;

/// \returns the name of the standard library class \p RD, or an empty string
/// if it is not one.
static StringRef getStdClassName(const CXXRecordDecl *RD) {
  if (!RD->isInStdNamespace() || !RD->getIdentifier())
    return "";
  return RD->getName();
}

static std::optional<LibraryPrecondition>
getConstructionPrecondition(const CXXConstructExpr *Construct) {
  const CXXConstructorDecl *Ctor = Construct->getConstructor();
  StringRef Class = getStdClassName(Ctor->getParent());
  // A view or string built from a pointer trusts the extent it is given, or
  // the null terminator it looks for; the library cannot check either.
  bool FromPointer =
      Ctor->getNumParams() >= 1 &&
      Ctor->getParamDecl(0)->getType().getNonReferenceType()->isPointerType();
  if (FromPointer &&
      llvm::is_contained({"span", "basic_string_view", "basic_string"}, Class))
    return LibraryPrecondition{ObligationCategory::Bounds, Ctor,
                               /*Checkable=*/false};
  return std::nullopt;
}

std::optional<LibraryPrecondition> ssaf::getLibraryPrecondition(const Expr *E) {
  if (const auto *Construct = dyn_cast<CXXConstructExpr>(E))
    return getConstructionPrecondition(Construct);
  const auto *Call = dyn_cast<CallExpr>(E);
  if (!Call)
    return std::nullopt;
  const auto *MD = dyn_cast_or_null<CXXMethodDecl>(Call->getDirectCallee());
  if (!MD)
    return std::nullopt;
  StringRef Class = getStdClassName(MD->getParent());
  if (Class.empty())
    return std::nullopt;
  OverloadedOperatorKind Op = MD->getOverloadedOperator();
  StringRef Name = MD->getIdentifier() ? MD->getName() : "";
  auto Precondition = [MD](ObligationCategory C) {
    return LibraryPrecondition{C, MD, /*Checkable=*/true};
  };

  bool IsSequence = llvm::is_contained(
      {"vector", "array", "deque", "span", "basic_string", "basic_string_view"},
      Class);
  // Note that `basic_string::operator[]` accepts the position of the null
  // terminator, which may only be read.
  if (IsSequence && Op == OO_Subscript)
    return Precondition(ObligationCategory::Bounds);
  // Accessing or removing the first or last element of an empty sequence, and
  // slicing one beyond its end.
  if ((IsSequence || Class == "list") &&
      llvm::is_contained({"front", "back"}, Name))
    return Precondition(ObligationCategory::Bounds);
  if (llvm::is_contained({"vector", "deque", "basic_string", "list"}, Class) &&
      llvm::is_contained({"pop_back", "pop_front"}, Name))
    return Precondition(ObligationCategory::Bounds);
  if (Class == "basic_string_view" &&
      llvm::is_contained({"remove_prefix", "remove_suffix"}, Name))
    return Precondition(ObligationCategory::Bounds);
  if (Class == "span" && llvm::is_contained({"first", "last", "subspan"}, Name))
    return Precondition(ObligationCategory::Bounds);

  bool IsDereference = Op == OO_Star || Op == OO_Arrow;
  // Accessing the value of an empty optional.
  if (Class == "optional" && IsDereference)
    return Precondition(ObligationCategory::Precondition);
  // Unlike raw pointers, smart pointers are not tracked by the known-non-null
  // analysis; their lifetime is that of the smart pointer itself.
  if (Class == "unique_ptr" || Class == "shared_ptr") {
    if (IsDereference)
      return Precondition(ObligationCategory::Null);
    if (Op == OO_Subscript)
      return Precondition(ObligationCategory::Bounds);
  }
  return std::nullopt;
}

/// \returns whether \p S calls `std::is_constant_evaluated` or the like.
static bool mentionsConstantEvaluation(const Stmt *S) {
  if (!S)
    return false;
  if (const auto *Call = dyn_cast<CallExpr>(S)) {
    if (Call->getBuiltinCallee() == Builtin::BI__builtin_is_constant_evaluated)
      return true;
    if (const FunctionDecl *FD = Call->getDirectCallee();
        FD && FD->getIdentifier() &&
        FD->getName().contains("is_constant_evaluated"))
      return true;
  }
  return llvm::any_of(S->children(), mentionsConstantEvaluation);
}

/// \returns whether executing \p S starts by calling a function that does
/// not return, as an assertion handler does.
static bool stops(const Stmt *S) {
  while (true) {
    if (const auto *CS = dyn_cast_or_null<CompoundStmt>(S))
      S = CS->body_empty() ? nullptr : CS->body_front();
    else if (const auto *Cleanups = dyn_cast_or_null<ExprWithCleanups>(S))
      S = Cleanups->getSubExpr();
    else if (const auto *Cast = dyn_cast_or_null<CastExpr>(S);
             Cast && Cast->getType()->isVoidType())
      S = Cast->getSubExpr();
    else if (const auto *Paren = dyn_cast_or_null<ParenExpr>(S))
      S = Paren->getSubExpr();
    else
      break;
  }
  const auto *Call = dyn_cast_or_null<CallExpr>(S);
  if (!Call)
    return false;
  // Unreachable code and assumptions make a violation undefined behavior
  // rather than stop the program.
  unsigned Builtin = Call->getBuiltinCallee();
  if (Builtin == Builtin::BI__builtin_unreachable ||
      Builtin == Builtin::BI__builtin_assume)
    return false;
  const FunctionDecl *Callee = Call->getDirectCallee();
  return Callee && Callee->isNoReturn();
}

/// \returns whether \p S contains a check that stops the program at run time.
/// \p ConstantEvaluation is whether \p S only runs during constant evaluation
/// when it is reached.
static bool containsStoppingCheck(const Stmt *S, bool ConstantEvaluation) {
  if (!S)
    return false;
  const Stmt *Cond = nullptr;
  const Stmt *Branches[2] = {nullptr, nullptr};
  if (const auto *If = dyn_cast<IfStmt>(S)) {
    if (If->isConsteval()) {
      const Stmt *AtRunTime =
          If->isNegatedConsteval() ? If->getThen() : If->getElse();
      return containsStoppingCheck(AtRunTime, ConstantEvaluation);
    }
    Cond = If->getCond();
    Branches[0] = If->getThen();
    Branches[1] = If->getElse();
  } else if (const auto *CO = dyn_cast<ConditionalOperator>(S)) {
    Cond = CO->getCond();
    Branches[0] = CO->getTrueExpr();
    Branches[1] = CO->getFalseExpr();
  }
  if (Cond) {
    ConstantEvaluation |= mentionsConstantEvaluation(Cond);
    if (!ConstantEvaluation && (stops(Branches[0]) || stops(Branches[1])))
      return true;
  }
  return llvm::any_of(S->children(), [&](const Stmt *Child) {
    return containsStoppingCheck(Child, ConstantEvaluation);
  });
}

bool LibraryChecks::stopsOnViolation(const FunctionDecl *Callee) {
  auto [It, Inserted] = Cache.try_emplace(Callee, false);
  if (!Inserted)
    return It->second;
  const FunctionDecl *Definition = nullptr;
  if (!Callee->hasBody(Definition) ||
      !Ctx.getSourceManager().isInSystemHeader(Definition->getLocation()))
    return false;
  // The program may call a copy of an explicitly instantiated function built
  // with another configuration of the library.
  if (Definition->getTemplateSpecializationKind() ==
          TSK_ExplicitInstantiationDeclaration &&
      !Definition->hasAttr<ExcludeFromExplicitInstantiationAttr>())
    return false;
  return It->second = containsStoppingCheck(Definition->getBody(),
                                            /*ConstantEvaluation=*/false);
}
