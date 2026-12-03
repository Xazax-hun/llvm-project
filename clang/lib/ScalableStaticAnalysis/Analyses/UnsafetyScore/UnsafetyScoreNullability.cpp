//===- UnsafetyScoreNullability.cpp ---------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreNullability.h"
#include "UnsafetyScoreNonNull.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclObjC.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/Analysis/Analyses/UninitializedValues.h"
#include "clang/Analysis/AnalysisDeclContext.h"
#include "clang/Analysis/CFG.h"
#include "clang/Analysis/FlowSensitive/AdornedCFG.h"
#include "clang/Analysis/FlowSensitive/DataflowAnalysis.h"
#include "clang/Analysis/FlowSensitive/DataflowAnalysisContext.h"
#include "clang/Analysis/FlowSensitive/DataflowEnvironment.h"
#include "clang/Analysis/FlowSensitive/Models/Nullability/PointerNullability.h"
#include "clang/Analysis/FlowSensitive/Models/Nullability/PointerNullabilityAnalysis.h"
#include "clang/Analysis/FlowSensitive/WatchedLiteralsSolver.h"
#include "clang/Basic/SourceManager.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/Error.h"
#include <string>
#include <vector>

using namespace clang;
using namespace ssaf;

/// What a pointer, block pointer, Objective-C object pointer, member pointer
/// or reference type points to.
static QualType pointeeOf(QualType T) {
  if (const auto *PT = T->getAs<PointerType>())
    return PT->getPointeeType();
  if (const auto *BT = T->getAs<BlockPointerType>())
    return BT->getPointeeType();
  if (const auto *OT = T->getAs<ObjCObjectPointerType>())
    return OT->getPointeeType();
  if (const auto *MPT = T->getAs<MemberPointerType>())
    return MPT->getPointeeType();
  if (const auto *RT = T->getAs<ReferenceType>())
    return RT->getPointeeType();
  return {};
}

/// Calls \p F on \p MD and every method it overrides, directly or not, until
/// \p F returns true. \returns whether it did.
static bool anyOverridden(const CXXMethodDecl *MD,
                          llvm::function_ref<bool(const CXXMethodDecl &)> F) {
  llvm::SmallVector<const CXXMethodDecl *, 4> Worklist{MD};
  llvm::SmallPtrSet<const CXXMethodDecl *, 4> Visited{MD};
  while (!Worklist.empty()) {
    const CXXMethodDecl *M = Worklist.pop_back_val();
    if (F(*M))
      return true;
    for (const CXXMethodDecl *O : M->overridden_methods())
      if (Visited.insert(O).second)
        Worklist.push_back(O);
  }
  return false;
}

/// \returns whether the body of \p FD (and its constructor initializers) only
/// reads the parameter \p P: every reference to it is loaded.
static bool onlyReads(const ParmVarDecl *P, const FunctionDecl &FD) {
  llvm::SmallVector<const Stmt *, 16> Worklist{FD.getBody()};
  if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(&FD))
    for (const CXXCtorInitializer *Init : Ctor->inits())
      Worklist.push_back(Init->getInit());
  unsigned References = 0, Reads = 0;
  while (!Worklist.empty()) {
    const Stmt *S = Worklist.pop_back_val();
    if (!S)
      continue;
    if (const auto *DRE = dyn_cast<DeclRefExpr>(S); DRE && DRE->getDecl() == P)
      ++References;
    if (const auto *ICE = dyn_cast<ImplicitCastExpr>(S);
        ICE && ICE->getCastKind() == CK_LValueToRValue)
      if (const auto *DRE =
              dyn_cast<DeclRefExpr>(ICE->getSubExpr()->IgnoreParens());
          DRE && DRE->getDecl() == P)
        ++Reads;
    llvm::append_range(Worklist, S->children());
  }
  return References == Reads;
}

const Expr *ssaf::ignoreParensAndFullExprs(const Expr *E) {
  while (true) {
    E = E->IgnoreParens();
    const auto *FE = dyn_cast<FullExpr>(E);
    if (!FE)
      return E;
    E = FE->getSubExpr();
  }
}

NullabilityModel::NullabilityModel(ASTContext &Ctx)
    : Ctx(Ctx), SM(Ctx.getSourceManager()) {}

bool NullabilityModel::isNonNullPointer(QualType T) {
  return !T.isNull() && T->isObjectPointerType() &&
         T->getNullability() == NullabilityKind::NonNull;
}

bool NullabilityModel::nonNullByInstantiation(const Expr *E) const {
  if (const auto *ME = dyn_cast<MemberExpr>(E)) {
    const auto *F = dyn_cast<FieldDecl>(ME->getMemberDecl());
    if (!F || !SM.isInSystemHeader(F->getLocation()))
      return false;
    const auto *RD = dyn_cast<CXXRecordDecl>(F->getParent());
    const CXXRecordDecl *Pattern =
        RD ? RD->getTemplateInstantiationPattern() : nullptr;
    if (!Pattern)
      return false;
    for (const FieldDecl *PF : Pattern->fields())
      if (PF->getFieldIndex() == F->getFieldIndex())
        return !isNonNullPointer(PF->getType());
    return true;
  }
  const auto *Call = dyn_cast<CallExpr>(E);
  const FunctionDecl *FD = Call ? Call->getDirectCallee() : nullptr;
  if (!FD || !SM.isInSystemHeader(FD->getLocation()))
    return false;
  const FunctionDecl *Pattern = FD->getTemplateInstantiationPattern();
  if (!Pattern)
    return false;
  QualType Result = Pattern->getReturnType();
  if (const auto *Ref = Result->getAs<ReferenceType>())
    Result = Ref->getPointeeType();
  return !isNonNullPointer(Result) && !Pattern->hasAttr<ReturnsNonNullAttr>();
}

bool NullabilityModel::isDeclaredNonNull(const Expr *E, Assumptions *Assumes) {
  Assumptions Local;
  Assumptions &Out = Assumes ? *Assumes : Local;
  size_t Before = Out.size();
  while (true) {
    E = ignoreParensAndFullExprs(E);
    if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E)) {
      switch (ICE->getCastKind()) {
      case CK_LValueToRValue:
      case CK_NoOp:
      case CK_BitCast:
      case CK_DerivedToBase:
      case CK_UncheckedDerivedToBase:
        E = ICE->getSubExpr();
        continue;
      default:
        return false;
      }
    }
    if (const auto *CO = dyn_cast<ConditionalOperator>(E))
      return isDeclaredNonNull(CO->getTrueExpr(), &Out) &&
             isDeclaredNonNull(CO->getFalseExpr(), &Out) &&
             (Assumes || Out.size() == Before);
    if (const auto *BCO = dyn_cast<BinaryConditionalOperator>(E))
      return isDeclaredNonNull(BCO->getCommon(), &Out) &&
             isDeclaredNonNull(BCO->getFalseExpr(), &Out) &&
             (Assumes || Out.size() == Before);
    if (const auto *BO = dyn_cast<BinaryOperator>(E)) {
      // An assignment stores a value that is charged, and is the variable.
      // Offsetting a non-null pointer by an integer leaves it non-null (or
      // violates the Bounds obligation of the arithmetic).
      switch (BO->getOpcode()) {
      case BO_Comma:
        E = BO->getRHS();
        continue;
      case BO_Assign:
      case BO_AddAssign:
      case BO_SubAssign:
        E = BO->getLHS();
        continue;
      case BO_Add:
      case BO_Sub:
        if (!E->getType()->isPointerType())
          return false;
        E = BO->getLHS()->getType()->isPointerType() ? BO->getLHS()
                                                     : BO->getRHS();
        continue;
      default:
        break;
      }
    }
    if (const auto *UO = dyn_cast<UnaryOperator>(E);
        UO && UO->isIncrementDecrementOp() && E->getType()->isPointerType()) {
      E = UO->getSubExpr();
      continue;
    }
    break;
  }
  if (UninitializedReads.contains(E))
    return false;
  bool Trusted = [&] {
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E)) {
      if (const auto *P = dyn_cast<ParmVarDecl>(DRE->getDecl()))
        return trustsParam(P, Out);
      const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
      return VD && isNonNullPointer(E->getType()) && assume(VD, Out);
    }
    if (const auto *ME = dyn_cast<MemberExpr>(E)) {
      const auto *F = dyn_cast<FieldDecl>(ME->getMemberDecl());
      return F && isNonNullPointer(E->getType()) &&
             !nonNullByInstantiation(E) && assume(F, Out);
    }
    if (const auto *Call = dyn_cast<CallExpr>(E)) {
      if (!E->getType()->isObjectPointerType() || nonNullByInstantiation(E))
        return false;
      const FunctionDecl *FD = Call->getDirectCallee();
      if (!isNonNullPointer(E->getType()) &&
          !(FD && FD->hasAttr<ReturnsNonNullAttr>()))
        return false;
      return !FD || assume(FD, Out);
    }
    // The cast, and the store into what is read through a pointer, are
    // charged as conversions where the declaration the pointer comes from
    // is seen as here.
    if (isa<ExplicitCastExpr>(E))
      return isNonNullPointer(E->getType());
    if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E))
      return isNonNullPointer(E->getType()) && assumeRoots(ASE->getBase(), Out);
    if (const auto *UO = dyn_cast<UnaryOperator>(E))
      return UO->getOpcode() == UO_Deref && isNonNullPointer(E->getType()) &&
             assumeRoots(UO->getSubExpr(), Out);
    return false;
  }();
  return Trusted && (Assumes || Out.size() == Before);
}

bool NullabilityModel::assumeRoots(const Expr *E, Assumptions &Assumes) const {
  while (true) {
    E = ignoreParensAndFullExprs(E);
    if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E)) {
      E = ICE->getSubExpr();
      continue;
    }
    if (const auto *OVE = dyn_cast<OpaqueValueExpr>(E)) {
      E = OVE->getSourceExpr();
      if (!E)
        return false;
      continue;
    }
    if (const auto *CO = dyn_cast<ConditionalOperator>(E))
      return assumeRoots(CO->getTrueExpr(), Assumes) &&
             assumeRoots(CO->getFalseExpr(), Assumes);
    if (const auto *BCO = dyn_cast<BinaryConditionalOperator>(E))
      return assumeRoots(BCO->getCommon(), Assumes) &&
             assumeRoots(BCO->getFalseExpr(), Assumes);
    if (const auto *BO = dyn_cast<BinaryOperator>(E)) {
      if (BO->getOpcode() == BO_Comma)
        E = BO->getRHS();
      else if (BO->isAssignmentOp())
        E = BO->getLHS();
      else if (BO->isAdditiveOp())
        E = BO->getLHS()->getType()->isPointerType() ? BO->getLHS()
                                                     : BO->getRHS();
      else
        return false;
      continue;
    }
    if (const auto *UO = dyn_cast<UnaryOperator>(E)) {
      if (UO->getOpcode() != UO_Deref && UO->getOpcode() != UO_AddrOf &&
          UO->getOpcode() != UO_Extension && !UO->isIncrementDecrementOp())
        return false;
      E = UO->getSubExpr();
      continue;
    }
    if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E)) {
      E = ASE->getBase();
      continue;
    }
    if (const auto *Default = dyn_cast<CXXDefaultArgExpr>(E)) {
      E = Default->getExpr();
      continue;
    }
    if (const auto *Default = dyn_cast<CXXDefaultInitExpr>(E)) {
      E = Default->getExpr();
      continue;
    }
    if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E)) {
      E = MTE->getSubExpr();
      continue;
    }
    if (const auto *Call = dyn_cast<CallExpr>(E)) {
      if (const FunctionDecl *FD = Call->getDirectCallee())
        return !nonNullByInstantiation(Call) && assume(FD, Assumes);
      E = Call->getCallee();
      continue;
    }
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E)) {
      const ValueDecl *D = DRE->getDecl();
      if (const auto *BD = dyn_cast<BindingDecl>(D)) {
        E = BD->getBinding();
        if (!E)
          return false;
        continue;
      }
      // Objective-C messages are not charged their arguments.
      if (const auto *P = dyn_cast<ParmVarDecl>(D);
          P && isa<ObjCMethodDecl>(P->getDeclContext()))
        return false;
      return isa<VarDecl, FunctionDecl>(D) && assume(D, Assumes);
    }
    if (const auto *ME = dyn_cast<MemberExpr>(E)) {
      const ValueDecl *D = ME->getMemberDecl();
      return isa<VarDecl, FunctionDecl, FieldDecl>(D) &&
             !nonNullByInstantiation(ME) && assume(D, Assumes);
    }
    // What is read through a pointer a cast makes, or that points to a new
    // object, is charged where the pointer is made; anything else (an
    // Objective-C message or property, say) is not trusted.
    return isa<ExplicitCastExpr, CXXThisExpr, CXXNewExpr, CompoundLiteralExpr,
               StringLiteral, PredefinedExpr>(E);
  }
}

NullabilityModel::Reach NullabilityModel::reachOf(const NamedDecl *D) const {
  if (SM.isInSystemHeader(D->getLocation()))
    return Reach::Local;
  const NamedDecl *Owner = D;
  if (const auto *P = dyn_cast<ParmVarDecl>(D))
    Owner = dyn_cast<FunctionDecl>(P->getDeclContext());
  if (!Owner)
    return Reach::Local;
  if (Owner->hasExternalFormalLinkage())
    return Reach::External;
  // A field of an anonymous struct has no linkage, but is that of the class
  // it is in.
  if (isa<FieldDecl>(D))
    for (const DeclContext *DC = D->getDeclContext();
         const auto *RD = dyn_cast<RecordDecl>(DC); DC = DC->getParent())
      if (RD->hasExternalFormalLinkage())
        return Reach::Untraceable;
  return Reach::Local;
}

bool NullabilityModel::assume(const NamedDecl *D, Assumptions &Assumes) const {
  switch (reachOf(D)) {
  case Reach::Local:
    return true;
  case Reach::External:
    Assumes.push_back(D);
    return true;
  case Reach::Untraceable:
    return false;
  }
  llvm_unreachable("unknown Reach");
}

/// Appends the shape of \p T (see NullabilityView) to \p Out.
static void appendShape(QualType T, std::string &Out) {
  while (!T.isNull()) {
    if (const auto *RT = T->getAs<ReferenceType>()) {
      Out += '&';
      T = RT->getPointeeType();
    } else if (const auto *PT = T->getAs<PointerType>()) {
      Out += NullabilityModel::isNonNullPointer(T) ? "*!" : "*";
      T = PT->getPointeeType();
    } else if (const auto *BT = T->getAs<BlockPointerType>()) {
      Out += '^';
      T = BT->getPointeeType();
    } else if (const auto *OT = T->getAs<ObjCObjectPointerType>()) {
      Out += '@';
      T = OT->getPointeeType();
    } else if (const auto *MPT = T->getAs<MemberPointerType>()) {
      Out += 'M';
      T = MPT->getPointeeType();
    } else if (const ArrayType *AT = T->getAsArrayTypeUnsafe()) {
      Out += '[';
      T = AT->getElementType();
    } else {
      const auto *FT = T->getAs<FunctionType>();
      if (!FT)
        return;
      Out += '(';
      appendShape(FT->getReturnType(), Out);
      Out += ';';
      const auto *Proto = dyn_cast<FunctionProtoType>(FT);
      if (!Proto) {
        Out += "?)";
        return;
      }
      for (auto [I, P] : llvm::enumerate(Proto->param_types())) {
        if (I)
          Out += ',';
        appendShape(P, Out);
      }
      Out += Proto->isVariadic() ? ",...)" : ")";
      return;
    }
  }
}

bool NullabilityModel::nonNullBelow(QualType T) const {
  QualType Inner = pointeeOf(T);
  if (const ArrayType *AT = Ctx.getAsArrayType(T); Inner.isNull() && AT)
    Inner = AT->getElementType();
  std::string Shape;
  if (!Inner.isNull())
    appendShape(Inner, Shape);
  return Shape.find('!') != std::string::npos;
}

std::string NullabilityModel::viewOf(const NamedDecl *D) const {
  llvm::SmallVector<std::string, 2> Shapes;
  auto Add = [&](std::string S) {
    if (!llvm::is_contained(Shapes, S))
      Shapes.push_back(std::move(S));
  };
  if (const auto *FD = dyn_cast<FunctionDecl>(D)) {
    for (const FunctionDecl *R : FD->redecls()) {
      std::string S = "(";
      appendShape(R->getReturnType(), S);
      if (R->hasAttr<ReturnsNonNullAttr>())
        S += '#';
      S += ';';
      // A call converts none of the arguments of a function without
      // prototype (only a definition has parameters then).
      if (!R->hasPrototype())
        S += '?';
      for (auto [I, P] : llvm::enumerate(R->parameters())) {
        if (I)
          S += ',';
        appendShape(P->getType(), S);
        if (P->getType()->isObjectPointerType() && hasNonNullAttribute(*R, I))
          S += '#';
      }
      S += R->isVariadic() ? ",...)" : ")";
      Add(std::move(S));
    }
  } else if (const auto *VD = dyn_cast<VarDecl>(D)) {
    for (const VarDecl *R : VD->redecls()) {
      std::string S;
      appendShape(R->getType(), S);
      Add(std::move(S));
    }
  } else if (const auto *F = dyn_cast<FieldDecl>(D)) {
    std::string S;
    appendShape(F->getType(), S);
    Add(std::move(S));
  }
  llvm::sort(Shapes);
  std::string View = llvm::join(Shapes, "|");
  if (View.find_first_of("*^@M&?") == std::string::npos)
    return {};
  return View;
}

bool NullabilityModel::hasNonNullAttribute(const FunctionDecl &FD,
                                           unsigned Index) {
  if (Index < FD.getNumParams() &&
      FD.getParamDecl(Index)->hasAttr<NonNullAttr>())
    return true;
  return llvm::any_of(
      FD.specific_attrs<NonNullAttr>(),
      [&](const NonNullAttr *A) { return A->isNonNull(Index); });
}

llvm::SmallVector<const FunctionDecl *, 2>
NullabilityModel::withOverridden(const FunctionDecl &FD) {
  llvm::SmallVector<const FunctionDecl *, 2> Result;
  if (const auto *MD = dyn_cast<CXXMethodDecl>(&FD))
    anyOverridden(MD, [&](const CXXMethodDecl &M) {
      Result.push_back(&M);
      return false;
    });
  else
    Result.push_back(&FD);
  return Result;
}

bool NullabilityModel::declaresNonNull(const FunctionDecl &FD, unsigned Index) {
  if (Index >= FD.getNumParams())
    return false;
  const ParmVarDecl *P = FD.getParamDecl(Index);
  if (!P->getType()->isObjectPointerType())
    return false;
  return isNonNullPointer(P->getType()) || hasNonNullAttribute(FD, Index);
}

bool NullabilityModel::requiresNonNullArgument(const FunctionDecl &FD,
                                               unsigned Index) const {
  return llvm::any_of(FD.redecls(), [&](const FunctionDecl *R) {
    return declaresNonNull(*R, Index);
  });
}

bool NullabilityModel::requiresNonNullReturn(const FunctionDecl &FD) const {
  if (!FD.getReturnType().getNonReferenceType()->isObjectPointerType())
    return false;
  auto Declares = [](const FunctionDecl &D) {
    return llvm::any_of(D.redecls(), [](const FunctionDecl *R) {
      return isNonNullPointer(R->getReturnType().getNonReferenceType()) ||
             R->hasAttr<ReturnsNonNullAttr>();
    });
  };
  if (const auto *MD = dyn_cast<CXXMethodDecl>(&FD))
    return anyOverridden(MD, Declares);
  return Declares(FD);
}

bool NullabilityModel::trustsParam(const ParmVarDecl *P, Assumptions &Assumes) {
  if (!trustsParam(P))
    return false;
  const auto *FD = dyn_cast<FunctionDecl>(P->getDeclContext());
  if (!FD)
    return true;
  // The calls that see the function, or a method it overrides, without the
  // parameter declared non-null are not charged.
  unsigned I = P->getFunctionScopeIndex();
  for (const FunctionDecl *O : withOverridden(*FD))
    if (!assume(O->getParamDecl(I), Assumes))
      return false;
  return true;
}

bool NullabilityModel::trustsParam(const ParmVarDecl *P) {
  if (auto It = TrustedParams.find(P); It != TrustedParams.end())
    return It->second;
  bool Trusted = [&] {
    const DeclContext *DC = P->getDeclContext();
    // A block is called through its type, whose parameters a call converts
    // to; converting the block to another type is charged.
    if (isa<BlockDecl>(DC))
      return isNonNullPointer(P->getType());
    // Objective-C methods are not called as functions are: their arguments
    // are not charged.
    const auto *FD = dyn_cast<FunctionDecl>(DC);
    if (!FD || FD->isMain())
      return false;
    unsigned I = P->getFunctionScopeIndex();
    // A call that sees a declaration that does not declare it non-null is
    // not charged.
    if (!llvm::all_of(FD->redecls(), [&](const FunctionDecl *R) {
          return declaresNonNull(*R, I);
        }))
      return false;
    if (const auto *MD = dyn_cast<CXXMethodDecl>(FD);
        MD && anyOverridden(MD, [&](const CXXMethodDecl &O) {
          return !declaresNonNull(O, I);
        }))
      return false;
    // The attribute does not make the parameter's type non-null: assigning
    // it is not charged. Without the body, its translation unit decides.
    const FunctionDecl *Def = FD->getDefinition();
    if (!Def)
      return true;
    const ParmVarDecl *DefP = Def->getParamDecl(I);
    return isNonNullPointer(DefP->getType()) || onlyReads(DefP, *Def);
  }();
  TrustedParams[P] = Trusted;
  return Trusted;
}

namespace {
/// Collects the reads of local variables that clang's uninitialized-values
/// analysis finds may read them uninitialized, and those of `int *p = p;`.
class UninitializedReadFinder final : public UninitVariablesHandler {
public:
  explicit UninitializedReadFinder(llvm::DenseSet<const Expr *> &Reads)
      : Reads(Reads) {}

  void handleUseOfUninitVariable(const VarDecl *,
                                 const UninitUse &Use) override {
    Reads.insert(Use.getUser());
  }

  void handleSelfInit(const VarDecl *VD) override {
    llvm::SmallVector<const Stmt *, 8> Worklist{VD->getInit()};
    while (!Worklist.empty()) {
      const Stmt *S = Worklist.pop_back_val();
      if (!S)
        continue;
      if (const auto *DRE = dyn_cast<DeclRefExpr>(S);
          DRE && DRE->getDecl() == VD)
        Reads.insert(DRE);
      llvm::append_range(Worklist, S->children());
    }
  }

private:
  llvm::DenseSet<const Expr *> &Reads;
};
} // namespace

/// \returns the field \p E reads of the object `this` points to, directly or
/// through anonymous structs and unions, if it reads one.
static const FieldDecl *thisField(const MemberExpr *E) {
  const auto *F = dyn_cast<FieldDecl>(E->getMemberDecl());
  if (!F)
    return nullptr;
  const Expr *Base = E->getBase()->IgnoreParenImpCasts();
  while (const auto *ME = dyn_cast<MemberExpr>(Base)) {
    const auto *Anon = dyn_cast<FieldDecl>(ME->getMemberDecl());
    if (!Anon || !Anon->isAnonymousStructOrUnion())
      return nullptr;
    Base = ME->getBase()->IgnoreParenImpCasts();
  }
  return isa<CXXThisExpr>(Base) ? F : nullptr;
}

/// \returns the class \p F is a member of, through anonymous structs and
/// unions.
static const RecordDecl *outerClass(const FieldDecl *F) {
  const RecordDecl *RD = F->getParent();
  while (RD->isAnonymousStructOrUnion()) {
    const auto *Outer = dyn_cast<RecordDecl>(RD->getDeclContext());
    if (!Outer)
      break;
    RD = Outer;
  }
  return RD;
}

void NullabilityModel::enterContributor(const Decl *D) {
  UninitializedReads.clear();
  // The reads in Init of the fields of Class not yet initialized.
  auto MarkEarlyReads =
      [&](const Expr *Init, const RecordDecl *Class,
          const llvm::SmallPtrSetImpl<const FieldDecl *> &Initialized) {
        llvm::SmallVector<const Stmt *, 8> Worklist{Init};
        while (!Worklist.empty()) {
          const Stmt *S = Worklist.pop_back_val();
          if (!S || isa<LambdaExpr, BlockExpr>(S))
            continue;
          if (const auto *ME = dyn_cast<MemberExpr>(S))
            if (const FieldDecl *F = thisField(ME);
                F && outerClass(F) == Class && !Initialized.contains(F))
              UninitializedReads.insert(ME);
          llvm::append_range(Worklist, S->children());
        }
      };
  // Constructor initializers, and default member initializers, run in the
  // order of the members.
  if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(D);
      Ctor && Ctor->doesThisDeclarationHaveABody()) {
    llvm::SmallPtrSet<const FieldDecl *, 8> Initialized;
    for (const CXXCtorInitializer *Init : Ctor->inits()) {
      MarkEarlyReads(Init->getInit(), Ctor->getParent(), Initialized);
      if (const FieldDecl *F = Init->getAnyMember())
        Initialized.insert(F);
    }
  }
  if (const auto *RD = dyn_cast<RecordDecl>(D)) {
    llvm::SmallPtrSet<const FieldDecl *, 8> Initialized;
    for (const FieldDecl *F : RD->fields()) {
      if (const Expr *Init = F->getInClassInitializer())
        MarkEarlyReads(Init, outerClass(F), Initialized);
      Initialized.insert(F);
    }
  }

  // Only a function with a local variable declared non-null needs the
  // uninitialized-values analysis.
  const auto *FD = dyn_cast<FunctionDecl>(D);
  if (!FD || !FD->doesThisDeclarationHaveABody() || FD->isDependentContext())
    return;
  bool HasNonNullLocal = false;
  llvm::SmallVector<const Stmt *, 32> Worklist{FD->getBody()};
  while (!Worklist.empty() && !HasNonNullLocal) {
    const Stmt *S = Worklist.pop_back_val();
    if (!S)
      continue;
    if (const auto *DS = dyn_cast<DeclStmt>(S))
      HasNonNullLocal = llvm::any_of(DS->decls(), [](const Decl *X) {
        const auto *VD = dyn_cast<VarDecl>(X);
        return VD && VD->isLocalVarDecl() && isNonNullPointer(VD->getType());
      });
    llvm::append_range(Worklist, S->children());
  }
  if (!HasNonNullLocal)
    return;
  AnalysisDeclContextManager Manager(Ctx);
  AnalysisDeclContext *AC = Manager.getContext(FD);
  AC->getCFGBuildOptions().setAllAlwaysAdd();
  if (const CFG *G = AC->getCFG()) {
    UninitializedReadFinder Finder(UninitializedReads);
    UninitVariablesAnalysisStats Stats{};
    runUninitializedVariablesAnalysis(*FD, *G, *AC, Finder, Stats);
    return;
  }
  // Without the analysis, no local variable is known to be initialized.
  Worklist.assign({FD->getBody()});
  while (!Worklist.empty()) {
    const Stmt *S = Worklist.pop_back_val();
    if (!S)
      continue;
    if (const auto *DRE = dyn_cast<DeclRefExpr>(S))
      if (const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
          VD && VD->isLocalVarDecl())
        UninitializedReads.insert(DRE);
    llvm::append_range(Worklist, S->children());
  }
}

bool NullabilityModel::holdsNonNull(QualType T) {
  if (T.isNull() || T->isDependentType())
    return false;
  if (isNonNullPointer(T))
    return true;
  if (const ArrayType *AT = Ctx.getAsArrayType(T))
    return holdsNonNull(AT->getElementType());
  const RecordDecl *RD = T->getAsRecordDecl();
  if (!RD || !(RD = RD->getDefinition()))
    return false;
  if (auto It = HoldsNonNull.find(RD); It != HoldsNonNull.end())
    return It->second;
  // A class cannot hold itself by value.
  HoldsNonNull[RD] = false;
  bool Holds = llvm::any_of(RD->fields(), [&](const FieldDecl *F) {
    return holdsNonNull(F->getType());
  });
  if (const auto *CRD = dyn_cast<CXXRecordDecl>(RD); CRD && !Holds)
    Holds = llvm::any_of(CRD->bases(), [&](const CXXBaseSpecifier &B) {
      return holdsNonNull(B.getType());
    });
  HoldsNonNull[RD] = Holds;
  return Holds;
}

bool NullabilityModel::defaultConstructionLeavesNull(const CXXRecordDecl *RD) {
  if (!RD || !(RD = RD->getDefinition()))
    return false;
  if (auto It = LeavesNull.find(RD); It != LeavesNull.end())
    return It->second;
  LeavesNull[RD] = false;
  // What a member or base of class type leaves: one with a user-provided
  // default constructor is charged in that constructor.
  auto LeavesIn = [&](QualType T) {
    while (const ArrayType *AT = Ctx.getAsArrayType(T))
      T = AT->getElementType();
    if (isNonNullPointer(T))
      return true;
    const CXXRecordDecl *Member = T->getAsCXXRecordDecl();
    return Member && Member->hasDefinition() &&
           !Member->getDefinition()->hasUserProvidedDefaultConstructor() &&
           defaultConstructionLeavesNull(Member);
  };
  bool Leaves = llvm::any_of(RD->fields(),
                             [&](const FieldDecl *F) {
                               return !F->hasInClassInitializer() &&
                                      LeavesIn(F->getType());
                             }) ||
                llvm::any_of(RD->bases(), [&](const CXXBaseSpecifier &B) {
                  return LeavesIn(B.getType());
                });
  LeavesNull[RD] = Leaves;
  return Leaves;
}

bool NullabilityModel::shapeEquals(QualType A, QualType B, unsigned Depth) {
  if (Depth > 8)
    return false;
  if (isNonNullPointer(A) != isNonNullPointer(B))
    return false;
  QualType PA = pointeeOf(A), PB = pointeeOf(B);
  if (!PA.isNull() && !PB.isNull())
    return shapeEquals(PA, PB, Depth + 1);
  const ArrayType *AA = Ctx.getAsArrayType(A), *AB = Ctx.getAsArrayType(B);
  if (AA && AB)
    return shapeEquals(AA->getElementType(), AB->getElementType(), Depth + 1);
  // A function is called with the arguments its type converts to.
  const auto *FA = A->getAs<FunctionType>(), *FB = B->getAs<FunctionType>();
  if (FA && FB) {
    if (!shapeEquals(FA->getReturnType(), FB->getReturnType(), Depth + 1))
      return false;
    const auto *PFA = dyn_cast<FunctionProtoType>(FA);
    const auto *PFB = dyn_cast<FunctionProtoType>(FB);
    if (PFA && PFB)
      for (unsigned I = 0,
                    N = std::min(PFA->getNumParams(), PFB->getNumParams());
           I < N; ++I)
        if (!shapeEquals(PFA->getParamType(I), PFB->getParamType(I), Depth + 1))
          return false;
    return true;
  }
  // A function viewed as something else (`void`, an Objective-C object) may
  // be called with arguments its type does not convert to.
  if (FA || FB)
    return !mentionsNonNull(FA ? A : B, Depth + 1);
  // A class, and its bases within it, have the same members.
  const auto *RA = A->getAsCXXRecordDecl(), *RB = B->getAsCXXRecordDecl();
  if (RA && RB &&
      (RA->getCanonicalDecl() == RB->getCanonicalDecl() ||
       (RA->hasDefinition() && RA->isDerivedFrom(RB)) ||
       (RB->hasDefinition() && RB->isDerivedFrom(RA))))
    return true;
  if (const RecordDecl *CA = A->getAsRecordDecl())
    if (const RecordDecl *CB = B->getAsRecordDecl();
        CB && CA->getCanonicalDecl() == CB->getCanonicalDecl())
      return true;
  // Otherwise the one views the other's bytes as something else: only a
  // pointer it holds declared `_Nonnull` (through pointers, it is the one
  // read through it that is charged) matters.
  return !holdsNonNull(A) && !holdsNonNull(B);
}

bool NullabilityModel::mentionsNonNull(QualType T, unsigned Depth) {
  if (T.isNull() || Depth > 8)
    return Depth > 8;
  if (isNonNullPointer(T) || holdsNonNull(T))
    return true;
  if (QualType P = pointeeOf(T); !P.isNull())
    return mentionsNonNull(P, Depth + 1);
  if (const ArrayType *AT = Ctx.getAsArrayType(T))
    return mentionsNonNull(AT->getElementType(), Depth + 1);
  const auto *FT = T->getAs<FunctionType>();
  if (!FT)
    return false;
  if (mentionsNonNull(FT->getReturnType(), Depth + 1))
    return true;
  const auto *Proto = dyn_cast<FunctionProtoType>(FT);
  return Proto && llvm::any_of(Proto->param_types(), [&](QualType P) {
           return mentionsNonNull(P, Depth + 1);
         });
}

bool NullabilityModel::aliasMismatch(const Expr *Source, QualType Target) {
  if (Source->isTypeDependent() || Target.isNull() || Target->isDependentType())
    return false;
  QualType From, To;
  if (const auto *Ref = Target->getAs<ReferenceType>()) {
    // A reference bound to a temporary is the only way to it.
    const Expr *Bound = ignoreParensAndFullExprs(Source);
    if (!Bound->isGLValue() || isa<MaterializeTemporaryExpr>(Bound))
      return false;
    From = Source->getType();
    To = Ref->getPointeeType();
  } else {
    To = pointeeOf(Target);
    if (To.isNull())
      return false;
    QualType S = Source->getType();
    if (const ArrayType *AT = Ctx.getAsArrayType(S))
      From = AT->getElementType();
    else if (S->isFunctionType())
      From = S;
    else
      From = pointeeOf(S);
    if (From.isNull())
      // An integer converted to a pointer may point to anything.
      return S->isIntegralOrEnumerationType() && holdsNonNull(To);
  }
  return !shapeEquals(From, To, 0);
}

bool NullabilityModel::agreesWithFlowModel(
    const FunctionDecl &FD,
    llvm::function_ref<bool(const Expr *)> IsDeclaredNonNull) {
  llvm::SmallVector<const Stmt *, 32> Worklist{FD.getBody()};
  if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(&FD))
    for (const CXXCtorInitializer *Init : Ctor->inits())
      Worklist.push_back(Init->getInit());
  bool C = !Ctx.getLangOpts().CPlusPlus;
  while (!Worklist.empty()) {
    const Stmt *S = Worklist.pop_back_val();
    if (!S)
      continue;
    llvm::append_range(Worklist, S->children());
    const auto *E = dyn_cast<Expr>(S);
    if (!E || E->isTypeDependent())
      continue;
    // A `_Nonnull` implicit conversion only converts a value where it is
    // charged (an argument, an initializer, an assigned or returned value).
    if (isNonNullPointer(E->getType()) &&
        !isa<ImplicitCastExpr, ParenExpr, FullExpr>(E) && !IsDeclaredNonNull(E))
      return false;
    if (const auto *UO = dyn_cast<UnaryOperator>(E);
        UO && UO->getOpcode() == UO_AddrOf) {
      const Expr *Operand = UO->getSubExpr()->IgnoreParens();
      if (refersToWeak(Operand) ||
          (C && (isa<ArraySubscriptExpr>(Operand) ||
                 (isa<UnaryOperator>(Operand) &&
                  cast<UnaryOperator>(Operand)->getOpcode() == UO_Deref))))
        return false;
    }
    if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E);
        ICE && ICE->getCastKind() == CK_ArrayToPointerDecay &&
        refersToWeak(ICE->getSubExpr()))
      return false;
  }
  return true;
}

/// \returns whether the part of \p G reachable from its entry has a cycle.
static bool hasCycle(const CFG &G) {
  enum : uint8_t { Unvisited, OnStack, Done };
  std::vector<uint8_t> State(G.getNumBlockIDs(), Unvisited);
  llvm::SmallVector<std::pair<const CFGBlock *, CFGBlock::const_succ_iterator>>
      Stack;
  const CFGBlock &Entry = G.getEntry();
  State[Entry.getBlockID()] = OnStack;
  Stack.push_back({&Entry, Entry.succ_begin()});
  while (!Stack.empty()) {
    auto &[B, It] = Stack.back();
    if (It == B->succ_end()) {
      State[B->getBlockID()] = Done;
      Stack.pop_back();
      continue;
    }
    const CFGBlock *Succ = *It++;
    if (!Succ)
      continue;
    uint8_t &S = State[Succ->getBlockID()];
    if (S == OnStack)
      return true;
    if (S == Unvisited) {
      S = OnStack;
      Stack.push_back({Succ, Succ->succ_begin()});
    }
  }
  return false;
}

llvm::DenseSet<const Expr *> ssaf::proveNonNullByFlow(
    const FunctionDecl &FD, llvm::ArrayRef<const Expr *> Values,
    NullabilityModel &Model, ASTContext &Ctx,
    llvm::function_ref<bool(const Expr *)> IsDeclaredNonNull) {
  using namespace dataflow;
  using namespace dataflow::nullability;
  // Budgets: a function the analysis is meant for takes far less.
  constexpr unsigned MaxBlocks = 512;
  constexpr std::int64_t MaxSATIterations = 200'000;

  llvm::DenseSet<const Expr *> Proven;
  if (Values.empty() || !FD.doesThisDeclarationHaveABody() ||
      FD.isDependentContext() ||
      !Model.agreesWithFlowModel(FD, IsDeclaredNonNull))
    return Proven;
  llvm::Expected<AdornedCFG> ACFG = AdornedCFG::build(FD);
  if (!ACFG) {
    llvm::consumeError(ACFG.takeError());
    return Proven;
  }
  const CFG &G = ACFG->getCFG();
  if (G.getNumBlockIDs() > MaxBlocks || hasCycle(G))
    return Proven;

  llvm::DenseSet<const Expr *> Wanted(Values.begin(), Values.end()), Unproven;
  WatchedLiteralsSolver Solver(MaxSATIterations);
  DataflowAnalysisContext AnalysisCtx(Solver);
  Environment Env(AnalysisCtx, FD);
  PointerNullabilityAnalysis Analysis(Ctx, Env);
  CFGEltCallbacks<PointerNullabilityAnalysis> Callbacks;
  Callbacks.After =
      [&](const CFGElement &Elt,
          const DataflowAnalysisState<PointerNullabilityLattice> &State) {
        std::optional<CFGStmt> S = Elt.getAs<CFGStmt>();
        const auto *E = S ? dyn_cast<Expr>(S->getStmt()) : nullptr;
        if (!E || !Wanted.contains(E))
          return;
        const PointerValue *PV = getPointerValue(E, State.Env);
        bool NonNull =
            PV && hasPointerNullState(*PV) &&
            getNullability(*PV, State.Env) == NullabilityKind::NonNull;
        (NonNull ? Proven : Unproven).insert(E);
      };
  // Each block of an acyclic CFG is visited once.
  auto Result = runDataflowAnalysis(*ACFG, Analysis, Env, Callbacks,
                                    /*MaxBlockVisits=*/2 * G.size() + 16);
  if (!Result || Solver.reachedLimit()) {
    if (!Result)
      llvm::consumeError(Result.takeError());
    return {};
  }
  for (const Expr *E : Unproven)
    Proven.erase(E);
  return Proven;
}
