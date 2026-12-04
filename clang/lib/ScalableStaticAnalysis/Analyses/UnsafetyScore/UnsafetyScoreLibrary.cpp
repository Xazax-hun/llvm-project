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
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/StmtCXX.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LifetimeAnnotations.h"
#include "clang/Basic/Builtins.h"
#include "clang/Basic/SourceManager.h"
#include "llvm/ADT/StringSwitch.h"

using namespace clang;
using namespace ssaf;

StringRef ssaf::getStdClassName(const CXXRecordDecl *RD) {
  if (!RD || !RD->isInStdNamespace() || !RD->getIdentifier())
    return "";
  return RD->getName();
}

/// \returns whether \p D is declared in namespace `std`, possibly in a
/// namespace or class nested in it (`std::__1::ranges`, `std::__fs`).
static bool isNestedInStd(const Decl *D) {
  for (const DeclContext *DC = D->getDeclContext(); DC; DC = DC->getParent())
    if (DC->isStdNamespace())
      return true;
  return false;
}

/// \returns whether the iterator class \p RD is an output iterator, as an
/// inserter is, whose operators only write through a container's interface:
/// its `iterator_category`, possibly inherited (from the deprecated
/// `std::iterator`), is `std::output_iterator_tag`.
static bool isOutputIterator(const CXXRecordDecl *RD) {
  if (!RD || !RD->hasDefinition())
    return false;
  RD = RD->getDefinition();
  IdentifierInfo &Category =
      RD->getASTContext().Idents.get("iterator_category");
  for (const NamedDecl *ND : RD->lookup(&Category))
    if (const auto *TD = dyn_cast<TypedefNameDecl>(ND)) {
      const CXXRecordDecl *Tag = TD->getUnderlyingType()->getAsCXXRecordDecl();
      return Tag && Tag->getIdentifier() &&
             Tag->getName() == "output_iterator_tag" && isNestedInStd(Tag);
    }
  return llvm::any_of(RD->bases(), [](const CXXBaseSpecifier &Base) {
    return isOutputIterator(Base.getType()->getAsCXXRecordDecl());
  });
}

/// \returns whether \p RD is an iterator of the standard library (libc++'s
/// `std::__wrap_iter` and `std::__bounded_iter`, libstdc++'s
/// `__gnu_cxx::__normal_iterator`, the iterators of the containers and of
/// the views, adaptors like `std::reverse_iterator`): using one outside its
/// range is undefined behavior, which only a bounded iterator checks. Output
/// iterators (`std::back_insert_iterator`, `std::ostream_iterator`) have no
/// range.
static bool isLibraryIterator(const CXXRecordDecl *RD) {
  if (!RD || !RD->getIdentifier())
    return false;
  const auto *NS = dyn_cast<NamespaceDecl>(RD->getEnclosingNamespaceContext());
  if (!isNestedInStd(RD) &&
      !(NS && NS->getIdentifier() && NS->getName() == "__gnu_cxx"))
    return false;
  StringRef Name = RD->getName();
  return (Name.ends_with_insensitive("iterator") || Name.ends_with("_iter")) &&
         !isOutputIterator(RD);
}

/// \returns whether the call \p Call of the operator \p Op on an iterator
/// moves or dereferences it: not the difference of two iterators.
static bool movesOrDereferences(const CallExpr *Call,
                                OverloadedOperatorKind Op) {
  switch (Op) {
  case OO_Star:
  case OO_Arrow:
  case OO_Subscript:
  case OO_Plus:
  case OO_PlusEqual:
  case OO_MinusEqual:
  case OO_PlusPlus:
  case OO_MinusMinus:
    return true;
  case OO_Minus:
    return Call->getNumArgs() == 2 &&
           Call->getArg(1)->getType()->isIntegralOrUnscopedEnumerationType();
  default:
    return false;
  }
}

/// \returns whether \p MD is a slicing member function template of a
/// `std::span` of static extent, `first<N>()` say, which checks its bounds
/// at compile time.
static bool slicesStaticSpanStatically(const CXXMethodDecl *MD) {
  const auto *Spec = dyn_cast<ClassTemplateSpecializationDecl>(MD->getParent());
  if (!MD->getPrimaryTemplate() || !Spec ||
      Spec->getTemplateArgs().size() != 2 ||
      Spec->getTemplateArgs()[1].getKind() != TemplateArgument::Integral)
    return false;
  // std::dynamic_extent is the largest size_t.
  return !Spec->getTemplateArgs()[1].getAsIntegral().isMaxValue();
}

static llvm::SmallVector<LibraryPrecondition, 2>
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
    return {{ObligationCategory::Bounds, Ctor, /*Checkable=*/false}};
  return {};
}

llvm::SmallVector<LibraryPrecondition, 2>
ssaf::getLibraryPrecondition(const Expr *E) {
  if (const auto *Construct = dyn_cast<CXXConstructExpr>(E))
    return getConstructionPrecondition(Construct);
  const auto *Call = dyn_cast<CallExpr>(E);
  if (!Call)
    return {};
  const FunctionDecl *Callee = Call->getDirectCallee();
  if (!Callee)
    return {};
  OverloadedOperatorKind Op = Callee->getOverloadedOperator();
  // An iterator's operator may be a member or not (`n + it`).
  if (movesOrDereferences(Call, Op) &&
      llvm::any_of(Call->arguments(), [](const Expr *Arg) {
        return isLibraryIterator(
            Arg->getType().getNonReferenceType()->getAsCXXRecordDecl());
      }))
    return {{ObligationCategory::Bounds, Callee, /*Checkable=*/true}};
  const auto *MD = dyn_cast<CXXMethodDecl>(Callee);
  if (!MD)
    return {};
  StringRef Class = getStdClassName(MD->getParent());
  if (Class.empty())
    return {};
  StringRef Name = MD->getIdentifier() ? MD->getName() : "";
  auto Precondition = [MD](ObligationCategory C,
                           bool Checkable = true) -> LibraryPrecondition {
    return {C, MD, Checkable};
  };

  bool IsSequence = llvm::is_contained(
      {"vector", "array", "deque", "span", "basic_string", "basic_string_view"},
      Class);
  // Note that `basic_string::operator[]` accepts the position of the null
  // terminator, which may only be read.
  if (IsSequence && Op == OO_Subscript)
    return {Precondition(ObligationCategory::Bounds)};
  // Accessing or removing the first or last element of an empty sequence, and
  // slicing one beyond its end.
  if ((IsSequence || Class == "list") &&
      llvm::is_contained({"front", "back"}, Name))
    return {Precondition(ObligationCategory::Bounds)};
  if (llvm::is_contained({"vector", "deque", "basic_string", "list"}, Class) &&
      llvm::is_contained({"pop_back", "pop_front"}, Name))
    return {Precondition(ObligationCategory::Bounds)};
  if (Class == "basic_string_view" &&
      llvm::is_contained({"remove_prefix", "remove_suffix"}, Name))
    return {Precondition(ObligationCategory::Bounds)};
  if (Class == "span" &&
      llvm::is_contained({"first", "last", "subspan"}, Name) &&
      !slicesStaticSpanStatically(MD))
    return {Precondition(ObligationCategory::Bounds)};

  bool IsDereference = Op == OO_Star || Op == OO_Arrow;
  // Accessing the value of an empty optional.
  if (Class == "optional" && IsDereference)
    return {Precondition(ObligationCategory::Precondition)};
  // A dereferenced smart pointer may be null (the known-non-null analysis
  // follows its null checks); its lifetime is that of the smart pointer.
  if (Class == "unique_ptr" || Class == "shared_ptr") {
    if (IsDereference)
      return {Precondition(ObligationCategory::Null)};
    // Indexing dereferences the pointer too. The checks of `operator[]` are
    // only about its bounds, which libc++ cannot check for trivially
    // destructible elements (no array cookie records the extent).
    if (Op == OO_Subscript)
      return {Precondition(ObligationCategory::Bounds, /*Checkable=*/false),
              Precondition(ObligationCategory::Null, /*Checkable=*/false)};
  }
  return {};
}

const Expr *ssaf::getAccessedView(const CallExpr *Call) {
  const auto *MD = dyn_cast_or_null<CXXMethodDecl>(Call->getDirectCallee());
  if (!MD || !MD->isImplicitObjectMemberFunction() ||
      !lifetimes::isGslPointerType(MD->getFunctionObjectParameterType()))
    return nullptr;
  const Expr *Object = nullptr;
  if (const auto *MCE = dyn_cast<CXXMemberCallExpr>(Call))
    Object = MCE->getImplicitObjectArgument();
  else if (isa<CXXOperatorCallExpr>(Call) && Call->getNumArgs())
    Object = Call->getArg(0);
  if (!Object)
    return nullptr;
  switch (MD->getOverloadedOperator()) {
  case OO_Star:
    return MD->getNumParams() == 0 ? Object : nullptr;
  case OO_Subscript:
    return Object;
  case OO_Arrow:
    return getLibraryPrecondition(Call).empty() ? nullptr : Object;
  case OO_None:
    break;
  default:
    return nullptr;
  }
  return llvm::is_contained({"span", "basic_string_view"},
                            getStdClassName(MD->getParent())) &&
                 MD->getIdentifier() &&
                 llvm::is_contained({"front", "back", "at"}, MD->getName())
             ? Object
             : nullptr;
}

bool ssaf::isViewType(QualType T) {
  return !T->isReferenceType() && !T->isDependentType() &&
         lifetimes::isGslPointerType(T);
}

bool ssaf::viewsConstElements(QualType T) {
  const auto *Spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(
      T->getAsCXXRecordDecl());
  StringRef Class = getStdClassName(Spec);
  if (Class == "basic_string_view")
    return true;
  return Class == "span" && Spec->getTemplateArgs().size() != 0 &&
         Spec->getTemplateArgs()[0].getKind() == TemplateArgument::Type &&
         Spec->getTemplateArgs()[0].getAsType().isConstQualified();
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

/// \returns whether \p Cond tests whether the code is being constant
/// evaluated: true if it holds exactly then, false if it holds exactly
/// otherwise (`!std::is_constant_evaluated()`).
static std::optional<bool> testsConstantEvaluation(const Stmt *Cond) {
  bool Holds = true;
  while (true) {
    const auto *E = dyn_cast_or_null<Expr>(Cond);
    if (!E)
      return std::nullopt;
    E = E->IgnoreParenImpCasts();
    if (const auto *UO = dyn_cast<UnaryOperator>(E);
        UO && UO->getOpcode() == UO_LNot) {
      Holds = !Holds;
      Cond = UO->getSubExpr();
      continue;
    }
    if (const auto *Call = dyn_cast<CallExpr>(E)) {
      if (Call->getBuiltinCallee() == Builtin::BI__builtin_expect) {
        Cond = Call->getArg(0);
        continue;
      }
      if (Call->getNumArgs() == 0 && mentionsConstantEvaluation(Call))
        return Holds;
    }
    return std::nullopt;
  }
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
    // `((void)message, __builtin_trap())`, as libc++'s _LIBCPP_VERBOSE_TRAP.
    else if (const auto *Comma = dyn_cast_or_null<BinaryOperator>(S);
             Comma && Comma->getOpcode() == BO_Comma)
      S = Comma->getRHS();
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

static bool containsStoppingCheck(const Stmt *S, bool ConstantEvaluation,
                                  const ASTContext &Ctx);

/// \returns whether the branch on \p Cond to \p Then or \p Else contains a
/// check that stops the program at run time (see containsStoppingCheck).
static bool branchContainsStoppingCheck(const Stmt *Cond, const Stmt *Then,
                                        const Stmt *Else,
                                        bool ConstantEvaluation,
                                        const ASTContext &Ctx) {
  bool ThenConstant = ConstantEvaluation, ElseConstant = ConstantEvaluation;
  if (std::optional<bool> Holds = testsConstantEvaluation(Cond))
    (*Holds ? ThenConstant : ElseConstant) = true;
  else if (mentionsConstantEvaluation(Cond))
    ThenConstant = ElseConstant = true;
  if ((!ThenConstant && stops(Then)) || (!ElseConstant && stops(Else)))
    return true;
  return containsStoppingCheck(Cond, ConstantEvaluation, Ctx) ||
         containsStoppingCheck(Then, ThenConstant, Ctx) ||
         containsStoppingCheck(Else, ElseConstant, Ctx);
}

/// \returns whether \p S contains a check that stops the program at run time.
/// \p ConstantEvaluation is whether \p S only runs during constant evaluation
/// when it is reached.
static bool containsStoppingCheck(const Stmt *S, bool ConstantEvaluation,
                                  const ASTContext &Ctx) {
  if (!S)
    return false;
  if (const auto *If = dyn_cast<IfStmt>(S)) {
    if (If->isConsteval()) {
      const Stmt *AtRunTime =
          If->isNegatedConsteval() ? If->getThen() : If->getElse();
      return containsStoppingCheck(AtRunTime, ConstantEvaluation, Ctx);
    }
    if (containsStoppingCheck(If->getInit(), ConstantEvaluation, Ctx) ||
        containsStoppingCheck(If->getConditionVariableDeclStmt(),
                              ConstantEvaluation, Ctx))
      return true;
    // Only one branch of `if constexpr` is instantiated.
    if (std::optional<const Stmt *> Taken = If->getNondiscardedCase(Ctx))
      return containsStoppingCheck(*Taken, ConstantEvaluation, Ctx);
    return branchContainsStoppingCheck(If->getCond(), If->getThen(),
                                       If->getElse(), ConstantEvaluation, Ctx);
  }
  if (const auto *CO = dyn_cast<ConditionalOperator>(S))
    return branchContainsStoppingCheck(CO->getCond(), CO->getTrueExpr(),
                                       CO->getFalseExpr(), ConstantEvaluation,
                                       Ctx);
  return llvm::any_of(S->children(), [&](const Stmt *Child) {
    return containsStoppingCheck(Child, ConstantEvaluation, Ctx);
  });
}

bool LibraryChecks::stopsOnViolation(const FunctionDecl *Callee) {
  Callee = Callee->getCanonicalDecl();
  auto [It, Inserted] = Cache.try_emplace(Callee, false);
  if (!Inserted)
    return It->second;
  const FunctionDecl *Definition = nullptr;
  if (!Callee->hasBody(Definition) || !Roots.isSystem(Definition))
    return false;
  // The program may call a copy of an explicitly instantiated function built
  // with another configuration of the library.
  if (Definition->getTemplateSpecializationKind() ==
          TSK_ExplicitInstantiationDeclaration &&
      !Definition->hasAttr<ExcludeFromExplicitInstantiationAttr>())
    return false;
  if (containsStoppingCheck(Definition->getBody(),
                            /*ConstantEvaluation=*/false, Ctx))
    return It->second = true;
  // An adaptor checks what the operations of the iterator it adapts check.
  const auto *MD = dyn_cast<CXXMethodDecl>(Definition);
  if (!MD || !llvm::is_contained({"reverse_iterator", "move_iterator"},
                                 getStdClassName(MD->getParent())))
    return false;
  unsigned Calls = 0;
  bool Checked =
      onlyCheckedIteratorOperations(Definition->getBody(), Calls) && Calls;
  // The cache may have grown, invalidating It.
  return Cache[Callee] = Checked;
}

bool LibraryChecks::onlyCheckedIteratorOperations(const Stmt *S,
                                                  unsigned &Calls) {
  if (!S)
    return true;
  if (const auto *Call = dyn_cast<CallExpr>(S)) {
    llvm::SmallVector<LibraryPrecondition, 2> Pre =
        getLibraryPrecondition(Call);
    if (Pre.size() != 1 || Pre[0].Category != ObligationCategory::Bounds ||
        !Pre[0].Checkable || !stopsOnViolation(Pre[0].Callee))
      return false;
    ++Calls;
  } else if (isa<ArraySubscriptExpr>(S)) {
    return false;
  } else if (const auto *UO = dyn_cast<UnaryOperator>(S)) {
    // Dereferencing, or moving, a pointer: a pointer adapted.
    if (UO->getOpcode() == UO_Deref ||
        (UO->isIncrementDecrementOp() &&
         UO->getSubExpr()->getType()->isPointerType()))
      return false;
  } else if (const auto *BO = dyn_cast<BinaryOperator>(S)) {
    if ((BO->isAdditiveOp() || BO->getOpcode() == BO_AddAssign ||
         BO->getOpcode() == BO_SubAssign) &&
        (BO->getLHS()->getType()->isPointerType() ||
         BO->getRHS()->getType()->isPointerType()))
      return false;
  }
  return llvm::all_of(S->children(), [&](const Stmt *Child) {
    return onlyCheckedIteratorOperations(Child, Calls);
  });
}
