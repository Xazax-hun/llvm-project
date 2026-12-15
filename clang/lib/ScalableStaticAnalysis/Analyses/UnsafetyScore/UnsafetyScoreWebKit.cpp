//===- UnsafetyScoreWebKit.cpp --------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Reuses the rules of the WebKit checkers (clangStaticAnalyzerWebKitSupport)
// to tell whether they would accept a pointer.
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreWebKit.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/ExprObjC.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LifetimeAnnotations.h"
#include "clang/Basic/SourceManager.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/ASTUtils.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/PtrTypesSemantics.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/RawPtrRefCheckerRules.h"
#include "clang/StaticAnalyzer/Checkers/WebKit/RawPtrRefSafetyModel.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"

using namespace clang;
using namespace ssaf;

namespace {

/// One policy of RawPtrRefSafetyModel and the mechanism standing for its
/// checkers.
struct Family {
  Mechanism By;
  std::unique_ptr<PtrRefSafetyModel> Model;
  /// What isUnsafePtr told of each type: looking up the reference counting
  /// methods in the bases of the pointee is slow, and the same types are
  /// asked about at every call. The ref-counted and checked models look at
  /// the canonical type only; the retained one at the typedef naming a Core
  /// Foundation type, so it is asked about the type as written.
  mutable llvm::DenseMap<QualType, bool> UnsafePtrs;
  /// For the retained model, the translation unit whose typedefs it is yet
  /// to learn the Core Foundation types from, as the checkers do.
  mutable const TranslationUnitDecl *Typedefs = nullptr;

  bool isUnsafePtr(QualType T) const {
    if (Typedefs)
      learnTypedefs();
    if (!Model->retainTypeChecker())
      T = T.getCanonicalType();
    auto [It, Inserted] = UnsafePtrs.try_emplace(T, false);
    if (Inserted)
      It->second = Model->isUnsafePtr(T).value_or(false);
    return It->second;
  }

private:
  /// Shows the retained model the typedefs of the translation unit, at the
  /// top level, in `extern "C"` blocks and in namespaces, where the
  /// frameworks declare their Core Foundation types.
  void learnTypedefs() const {
    RetainTypeChecker &RTC = *Model->retainTypeChecker();
    RTC.visitTranslationUnitDecl(Typedefs);
    llvm::SmallVector<const DeclContext *, 8> Work{Typedefs};
    Typedefs = nullptr;
    while (!Work.empty())
      for (const Decl *D : Work.pop_back_val()->decls()) {
        if (const auto *TD = dyn_cast<TypedefDecl>(D))
          RTC.visitTypedef(TD);
        else if (isa<LinkageSpecDecl, NamespaceDecl, ExportDecl>(D))
          Work.push_back(cast<DeclContext>(D));
      }
  }
};

} // namespace

class SaferCppModel::Impl {
public:
  explicit Impl(ASTContext &Ctx) : SM(Ctx.getSourceManager()), Ctx(Ctx) {
    Families.push_back(
        {Mechanism::WebKitRefCounted, makeRefPtrSafetyModel(), {}});
    Families.push_back(
        {Mechanism::WebKitChecked, makeCheckedPtrSafetyModel(), {}});
    Families.push_back({Mechanism::WebKitRetained,
                        makeRetainPtrSafetyModel(),
                        {},
                        Ctx.getTranslationUnitDecl()});
  }

  void decide(const FunctionDecl &FD, const Dereference &D, Obligation &O) {
    // `p[i]` accesses another object than the one `p` points to, which is
    // all the checkers vouch for.
    if (isa<ArraySubscriptExpr>(D.Site))
      return;
    llvm::SmallVector<const Family *, 3> Applicable;
    for (const Family &F : Families)
      if (F.isUnsafePtr(D.Pointer->getType()))
        Applicable.push_back(&F);
    if (Applicable.empty() || !visitedByCheckers(FD))
      return;
    FileID File = fileOf(D.Site->getBeginLoc());
    const auto *MemberCall = dyn_cast_or_null<CXXMemberCallExpr>(D.Call);
    for (const Family *F : Applicable) {
      if (MemberCall && callArgsChecksThis(MemberCall, *F)) {
        // The checker reports the object of the call unless it accepts it,
        // there, in the file of the obligation.
        if (fileOf(MemberCall->getImplicitObjectArgument()->getBeginLoc()) ==
            File)
          addConditionalVerdict(O.Conditional, F->By);
      } else if (accepts(D.Pointer, D.Pointer->getType(), *F)) {
        addConditionalVerdict(O.Conditional, F->By);
      }
    }
  }

  void decideArgument(const FunctionDecl &FD, const Expr *Call, const Expr *Arg,
                      QualType ParamType, CallArgument &A, bool Configured) {
    // The checker checks the default argument where it is written, in the
    // declaration of the callee.
    if (isa<CXXDefaultArgExpr>(Arg))
      return;
    llvm::SmallVector<const Family *, 3> Applicable;
    for (const Family &F : Families)
      if (F.isUnsafePtr(ParamType))
        Applicable.push_back(&F);
    if (Applicable.empty() || !visitedByCheckers(FD))
      return;
    const FunctionDecl *Callee = nullptr;
    if (const auto *CE = dyn_cast<CallExpr>(Call)) {
      // The checker does not look at some indirect calls at all.
      if (!callArgsCheckerVisitsCall(CE))
        return;
      Callee = CE->getDirectCallee();
    } else if (const auto *Message = dyn_cast<ObjCMessageExpr>(Call)) {
      // The checker checks every argument of a message whose method is
      // known.
      if (!Message->getMethodDecl())
        return;
    } else {
      Callee = cast<CXXConstructExpr>(Call)->getConstructor();
    }
    // The checker reports the argument unless it accepts it, there, in the
    // file of the call. It checks what a pointer conversion
    // (`dynamicDowncast`) is given where its result is used, through it:
    // where that is a guardian, nothing does (`RefPtr x = downcast(p)`).
    if (fileOf(Arg->getBeginLoc()) != fileOf(Call->getExprLoc()))
      return;
    for (const Family *F : Applicable)
      if (isa<ObjCMessageExpr>(Call) || guards(Callee, *F, Configured) ||
          (Callee && isPtrConversion(Callee)) ||
          !shouldSkipCallArgs(Call, argumentsOf(Call).size(), Callee, *F->Model,
                              TFA, SM))
        addConditionalVerdict(A.Conditional, F->By);
  }

private:
  /// \returns whether \p Callee constructs a smart pointer of the family
  /// \p F (or adopts into one, `adoptRef`, `retainPtr`, `adoptNS`), which
  /// the checkers do not check the argument of: the smart pointer is what
  /// keeps the object alive. A guardian function of the extraction
  /// configuration (\p Configured) guards for the family of the smart
  /// pointer it returns.
  static bool guards(const FunctionDecl *Callee, const Family &F,
                     bool Configured) {
    if (!Callee)
      return false;
    const auto *RD =
        Configured ? Callee->getReturnType()->getAsCXXRecordDecl() : nullptr;
    if (Configured && !RD)
      return false;
    switch (F.By) {
    case Mechanism::WebKitRefCounted:
      return RD ? isRefCounted(RD) : isCtorOfRefCounted(Callee);
    case Mechanism::WebKitChecked:
      return RD ? isCheckedPtr(RD) : isCtorOfCheckedPtr(Callee);
    default:
      return RD ? isRetainPtrOrOSPtr(RD) : isCtorOfRetainPtrOrOSPtr(Callee);
    }
  }

  static llvm::ArrayRef<const Expr *> argumentsOf(const Expr *Call) {
    if (const auto *CE = dyn_cast<CallExpr>(Call))
      return {CE->getArgs(), CE->getNumArgs()};
    const auto *Construct = cast<CXXConstructExpr>(Call);
    return {Construct->getArgs(), Construct->getNumArgs()};
  }

  FileID fileOf(SourceLocation L) const {
    return SM.getFileID(SM.getExpansionLoc(L));
  }

  /// \returns whether the WebKit checkers visit the body of \p FD. They
  /// skip template patterns (checking instantiations instead) and the
  /// classes implementing smart pointers.
  bool visitedByCheckers(const FunctionDecl &FD) const {
    if (FD.isTemplated())
      return false;
    for (const DeclContext *DC = FD.getDeclContext(); DC; DC = DC->getParent())
      if (const auto *RD = dyn_cast<CXXRecordDecl>(DC);
          RD && isSmartPtrClass(safeGetName(RD)))
        return false;
    return true;
  }

  /// \returns whether RawPtrRefCallArgsChecker checks the object of \p Call
  /// for \p F.
  bool callArgsChecksThis(const CXXMemberCallExpr *Call, const Family &F) {
    if (!callArgsCheckerVisitsCall(Call) ||
        isRefCountingOperation(Call->getMethodDecl()) ||
        shouldSkipCallArgs(Call, Call->getNumArgs(), Call->getDirectCallee(),
                           *F.Model, TFA, SM))
      return false;
    // The checker synthesizes `T &` for the implicit object parameter.
    QualType ThisType =
        Ctx.getLValueReferenceType(Call->getObjectType().getCanonicalType());
    return F.isUnsafePtr(ThisType);
  }

  /// \returns whether every origin of \p E is one RawPtrRefCallArgsChecker
  /// accepts for an argument for a parameter of type \p SinkType.
  bool accepts(const Expr *E, QualType SinkType, const Family &F) {
    const PtrRefSafetyModel &M = *F.Model;
    return tryToFindPtrOrigin(
        E, /*StopAtFirstRefCountedObj=*/true, M.checksForInteriorDestruction(),
        [&](const CXXRecordDecl *R) { return M.isSafePtr(R); },
        [&](QualType Ty) { return M.isSafePtrType(Ty); },
        [&](const Decl *D) { return M.isSafeDecl(D, SM); },
        [&](const Expr *Origin, bool IsSafe, bool /*FullExpressionTemporary*/,
            bool LifetimeBound) {
          return isCallArgOriginSafe(Origin, IsSafe, LifetimeBound, SinkType, M,
                                     EFA, [&](const Expr *Object) {
                                       return accepts(Object, QualType(), F);
                                     });
        });
  }

  const SourceManager &SM;
  ASTContext &Ctx;
  llvm::SmallVector<Family, 3> Families;
  TrivialFunctionAnalysis TFA;
  EnsureFunctionAnalysis EFA;
};

SaferCppModel::SaferCppModel(ASTContext &Ctx)
    : I(std::make_unique<Impl>(Ctx)) {}

SaferCppModel::~SaferCppModel() = default;

void SaferCppModel::decide(const FunctionDecl &FD, const Dereference &D,
                           Obligation &O) {
  I->decide(FD, D, O);
}

void SaferCppModel::decideArgument(const FunctionDecl &FD, const Expr *Call,
                                   const Expr *Arg, QualType ParamType,
                                   CallArgument &A, bool Configured) {
  I->decideArgument(FD, Call, Arg, ParamType, A, Configured);
}

/// \returns whether \p D is declared in the namespace `WTF` at the top level.
static bool isInWTF(const Decl &D) {
  const auto *NS =
      dyn_cast<NamespaceDecl>(D.getDeclContext()->getRedeclContext());
  return NS && NS->getName() == "WTF" &&
         NS->getDeclContext()->getRedeclContext()->isTranslationUnit();
}

bool ssaf::isCheckedBorrow(QualType T) {
  const auto *Spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(
      T->getAsCXXRecordDecl());
  if (!Spec || Spec->getName() != "Borrow" || !isInWTF(*Spec) ||
      Spec->getTemplateArgs().size() != 1 ||
      Spec->getTemplateArgs()[0].getKind() != TemplateArgument::Type)
    return false;
  const CXXRecordDecl *Borrowed =
      Spec->getTemplateArgs()[0].getAsType()->getAsCXXRecordDecl();
  if (!Borrowed || !Borrowed->hasDefinition())
    return false;
  // Deriving from CanBorrow declares both.
  bool Sets = false, Crashes = false;
  auto Find = [&](const CXXRecordDecl *RD) {
    for (const CXXMethodDecl *MD : RD->methods())
      if (const IdentifierInfo *II = MD->getIdentifier()) {
        Sets |= II->getName() == "setIsBorrowed";
        Crashes |= II->getName() == "crashIfBorrowed";
      }
    return !(Sets && Crashes);
  };
  Find(Borrowed->getDefinition());
  Borrowed->getDefinition()->forallBases(Find);
  return Sets && Crashes;
}

/// \returns whether \p FD itself carries `NODELETE`, as WebKit's checkers
/// recognize it (hasAnnotationForFunction in PtrTypesSemantics.cpp): on the
/// declaration (not inherited from an earlier one), or on its return type.
static bool declaresNoDelete(const FunctionDecl &FD) {
  auto IsNoDelete = [](llvm::StringRef A) { return A == "webkit.nodelete"; };
  for (const AnnotateAttr *A : FD.specific_attrs<AnnotateAttr>())
    if (!A->isInherited() && IsNoDelete(A->getAnnotation()))
      return true;
  const Type *T = FD.getReturnType().getTypePtrOrNull();
  if (const auto *MQ = dyn_cast_or_null<MacroQualifiedType>(T))
    T = MQ->desugar().getTypePtrOrNull();
  const auto *AT = dyn_cast_or_null<AttributedType>(T);
  const auto *A =
      AT ? dyn_cast_or_null<AnnotateTypeAttr>(AT->getAttr()) : nullptr;
  return A && IsNoDelete(A->getAnnotation());
}

const FunctionDecl *ssaf::getNoDeleteDeclaration(const Expr &By) {
  const auto *Call = dyn_cast<CallExpr>(&By);
  const FunctionDecl *Callee = Call ? Call->getDirectCallee() : nullptr;
  if (!Callee)
    return nullptr;
  if (lifetimes::destructsFirstArg(*Callee) &&
      !isa<CXXDestructorDecl>(Callee)) {
    // std::destroy_at runs the destructor of what it is given.
    const CXXRecordDecl *RD =
        Call->getNumArgs()
            ? Call->getArg(0)->getType()->getPointeeCXXRecordDecl()
            : nullptr;
    Callee = RD ? RD->getDestructor() : nullptr;
    if (!Callee)
      return nullptr;
  }
  if (lifetimes::isFreeingFunction(*Callee) || !Callee->hasBody())
    return nullptr;
  for (const FunctionDecl *R : Callee->redecls())
    if (declaresNoDelete(*R))
      return R;
  // As isNoDeleteFunction: a method a virtual one overrides.
  const auto *MD = dyn_cast<CXXMethodDecl>(Callee);
  if (!MD || !MD->isVirtual())
    return nullptr;
  llvm::SmallVector<const CXXMethodDecl *> Work(MD->overridden_methods());
  while (!Work.empty()) {
    const CXXMethodDecl *O = Work.pop_back_val();
    if (declaresNoDelete(*O))
      return O;
    llvm::append_range(Work, O->overridden_methods());
  }
  return nullptr;
}
