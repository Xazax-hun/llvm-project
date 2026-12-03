//===- UnsafetyScoreExtractor.cpp -----------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Collects the obligations of every contributor in a translation unit, the
// calls it makes, and the functions whose address it takes.
//
//===----------------------------------------------------------------------===//

#include "SSAFAnalysesCommon.h"
#include "UnsafetyScoreLibrary.h"
#include "UnsafetyScoreLifetime.h"
#include "UnsafetyScoreNonNull.h"
#include "UnsafetyScoreNullability.h"
#include "UnsafetyScoreParameters.h"
#include "UnsafetyScoreSafeBuffers.h"
#include "UnsafetyScoreToolchain.h"
#include "UnsafetyScoreWebKit.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/DynamicRecursiveASTVisitor.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/ExprConcepts.h"
#include "clang/AST/StmtCXX.h"
#include "clang/AST/TypeLoc.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LifetimeAnnotations.h"
#include "clang/Basic/Builtins.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/Lex/Lexer.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/ExtractorRegistry.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/TUSummaryExtractor.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/xxhash.h"
#include <algorithm>
#include <memory>
#include <set>
#include <tuple>

using namespace clang;
using namespace ssaf;

namespace {

/// \returns whether \p E is an array, i.e. a pointer that is known to point to
/// a live object of known extent before it decays. A weak array may not
/// exist, so its address may be null.
bool isArray(const Expr *E) {
  return E->IgnoreParenImpCasts()->getType()->isArrayType() && !refersToWeak(E);
}

bool isThis(const Expr *E) {
  return isa<CXXThisExpr>(E->IgnoreParenBaseCasts());
}

/// \returns whether \p RD says it owns what its pointer fields point to:
/// `[[gsl::Owner]]` or Swift's `SWIFT_SELF_CONTAINED`, which is
/// `swift_attr("import_owned")`. Only \p RD itself is asked (as an
/// instantiation of a template so annotated is, too), not the template it
/// specializes as lifetimes::isGslOwnerType does: an explicit or partial
/// specialization is a class of its own, which says nothing unless
/// annotated.
bool isOwnerClass(const CXXRecordDecl *RD) {
  if (RD->isUnion() || RD->isLambda())
    return false;
  return RD->hasAttr<OwnerAttr>() ||
         llvm::any_of(RD->specific_attrs<SwiftAttrAttr>(),
                      [](const SwiftAttrAttr *A) {
                        return A->getAttribute() == "import_owned";
                      });
}

/// \returns whether \p E is `p->` where `->` is an overloaded operator of the
/// standard library whose precondition is charged (see
/// getLibraryPrecondition), as that of `*` is. Any other `operator->` merely
/// returns a pointer, which the member access dereferences.
bool isChargedOverloadedArrow(const Expr *E) {
  const auto *Call = dyn_cast<CXXOperatorCallExpr>(E->IgnoreParenImpCasts());
  return Call && Call->getOperator() == OO_Arrow &&
         !getLibraryPrecondition(Call).empty();
}

/// \returns whether evaluating \p VD's initializer is guaranteed to happen at
/// compile time, where undefined behavior is an error.
bool isConstantInitialized(const VarDecl *VD) {
  return VD->isConstexpr() || VD->hasAttr<ConstInitAttr>();
}

/// \returns whether the explicit cast \p CE removes a qualifier at any level
/// of indirection, as `const_cast<T *>(cp)` does.
bool castsAwayQualifiers(const ExplicitCastExpr *CE, const ASTContext &Ctx) {
  QualType From = CE->getSubExprAsWritten()->getType();
  QualType To = CE->getTypeAsWritten();
  // A cast to a reference type views its operand as an object of the
  // referenced type, so compare pointers to both.
  if (const auto *Ref = To->getAs<ReferenceType>()) {
    From = Ctx.getPointerType(From);
    To = Ctx.getPointerType(Ref->getPointeeType());
  } else if (From->isArrayType()) {
    From = Ctx.getArrayDecayedType(From);
  }
  From = Ctx.getCanonicalType(From);
  To = Ctx.getCanonicalType(To);
  // The qualifiers of an array are those of its elements.
  auto RemovesQualifiers = [&] {
    Qualifiers FromQuals, ToQuals;
    Ctx.getUnqualifiedArrayType(From, FromQuals);
    Ctx.getUnqualifiedArrayType(To, ToQuals);
    return !ToQuals.compatiblyIncludes(FromQuals, Ctx);
  };
  bool Unwrapped = false;
  while (Ctx.UnwrapSimilarTypes(From, To)) {
    Unwrapped = true;
    if (RemovesQualifiers())
      return true;
  }
  // The last attempt may have unwrapped arrays, e.g. those pointers to arrays
  // point to, before it found no pointers.
  return Unwrapped && RemovesQualifiers();
}

/// \returns whether accessing an object of type \p From through a glvalue of
/// type \p To is allowed by the aliasing rules: through `char`, `unsigned
/// char` and `std::byte` (in C, any character type), or as the signed or
/// unsigned variant of its type.
bool mayAlias(QualType To, QualType From, const ASTContext &Ctx) {
  To = Ctx.getCanonicalType(To).getUnqualifiedType();
  From = Ctx.getCanonicalType(From).getUnqualifiedType();
  if (To->isVoidType() || To->isStdByteType())
    return true;
  if (To->isCharType() && (!Ctx.getLangOpts().CPlusPlus ||
                           !To->isSpecificBuiltinType(BuiltinType::SChar)))
    return true;
  if (To == From)
    return true;
  // The types `long` and `long long`, or `int` and `wchar_t`, are distinct
  // even where they have the same width.
  auto Unsigned = [&](QualType T) -> QualType {
    if (!T->isIntegerType() || T->isEnumeralType() || T->isBooleanType() ||
        (T->isAnyCharacterType() && !T->isCharType()))
      return QualType();
    return T->isSignedIntegerType() ? Ctx.getCorrespondingUnsignedType(T) : T;
  };
  QualType UnsignedTo = Unsigned(To);
  return !UnsignedTo.isNull() && UnsignedTo == Unsigned(From);
}

/// \returns whether reading an object of type \p T may read a trap
/// representation if its bytes are those of another type: a pointer, a
/// `bool`, or an aggregate holding one; with \p Enums, an enumeration too,
/// whose values may be limited to those of its enumerators.
bool mayHaveTrapRepresentation(QualType T, const ASTContext &Ctx, bool Enums,
                               unsigned Depth = 0) {
  T = T.getCanonicalType();
  if (T->isAnyPointerType() || T->isBlockPointerType() ||
      T->isMemberPointerType() || T->isBooleanType() ||
      (Enums && T->isEnumeralType()))
    return true;
  if (const ArrayType *AT = Ctx.getAsArrayType(T))
    return mayHaveTrapRepresentation(AT->getElementType(), Ctx, Enums,
                                     Depth + 1);
  const RecordDecl *RD = T->getAsRecordDecl();
  if (!RD || !(RD = RD->getDefinition()))
    return false;
  if (Depth > 8)
    return true;
  auto MayHave = [&](QualType Sub) {
    return mayHaveTrapRepresentation(Sub, Ctx, Enums, Depth + 1);
  };
  if (llvm::any_of(RD->fields(),
                   [&](const FieldDecl *F) { return MayHave(F->getType()); }))
    return true;
  const auto *CRD = dyn_cast<CXXRecordDecl>(RD);
  return CRD && llvm::any_of(CRD->bases(), [&](const CXXBaseSpecifier &B) {
           return MayHave(B.getType());
         });
}

/// \returns whether a step of a cast reinterprets the bits of its operand or
/// converts to a derived class without a check.
bool isUncheckedCastKind(const CastExpr *CE, const ASTContext &Ctx) {
  switch (CE->getCastKind()) {
  case CK_BitCast: {
    // Objective-C object and block pointers are not PointerTypes; messages to
    // them are checked by the runtime.
    QualType To = CE->getType();
    QualType From = CE->getSubExpr()->getType();
    if (!To->isPointerType() || !From->isPointerType())
      return false;
    return !mayAlias(To->getPointeeType(), From->getPointeeType(), Ctx);
  }
  case CK_LValueToRValueBitCast:
    // `__builtin_bit_cast` to a type with values that its bits may not be.
    return mayHaveTrapRepresentation(CE->getType(), Ctx, /*Enums=*/true);
  case CK_LValueBitCast:
  case CK_IntegralToPointer:
  case CK_BaseToDerived:
  case CK_BaseToDerivedMemberPointer:
  case CK_ReinterpretMemberPointer:
    return true;
  default:
    return false;
  }
}

/// \returns the expression naming the function a call calls, if it names
/// one, as `f` in `(&f)(x)` or `obj.f(x)`.
const Expr *getCalleeReference(const Expr *Callee) {
  while (true) {
    Callee = Callee->IgnoreParenImpCasts();
    if (const auto *Subst = dyn_cast<SubstNonTypeTemplateParmExpr>(Callee)) {
      Callee = Subst->getReplacement();
      continue;
    }
    if (const auto *UO = dyn_cast<UnaryOperator>(Callee);
        UO && (UO->getOpcode() == UO_AddrOf || UO->getOpcode() == UO_Deref)) {
      Callee = UO->getSubExpr();
      continue;
    }
    return Callee;
  }
}

/// \returns the function \p E names, if it names one other than as the
/// callee of a call: it may be called where no call shows it.
const FunctionDecl *getNamedFunction(const Expr *E) {
  if (const auto *DRE = dyn_cast<DeclRefExpr>(E))
    return dyn_cast<FunctionDecl>(DRE->getDecl());
  // Only a static member function may be named through an object without
  // being called.
  if (const auto *ME = dyn_cast<MemberExpr>(E))
    if (const auto *MD = dyn_cast<CXXMethodDecl>(ME->getMemberDecl());
        MD && MD->isStatic())
      return MD;
  return nullptr;
}

/// \returns the name of the scope or entity \p D in a readable name (see
/// UnsafetyScoreEntitySummary::Name), if it has a part in it.
std::optional<std::string> getNamePart(const Decl *D) {
  if (const auto *NS = dyn_cast<NamespaceDecl>(D)) {
    if (NS->isAnonymousNamespace())
      return "(anonymous namespace)";
    // Inline namespaces (std::__1) are transparent to lookup.
    if (NS->isInline())
      return std::nullopt;
    return NS->getName().str();
  }
  if (const auto *RD = dyn_cast<RecordDecl>(D)) {
    if (const auto *CRD = dyn_cast<CXXRecordDecl>(RD); CRD && CRD->isLambda())
      return "(lambda)";
    // A specialization is named as its template, without its arguments.
    if (const auto *Spec = dyn_cast<ClassTemplateSpecializationDecl>(RD))
      return Spec->getSpecializedTemplate()->getName().str();
    if (const IdentifierInfo *II = RD->getIdentifier())
      return II->getName().str();
    if (const TypedefNameDecl *TD = RD->getTypedefNameForAnonDecl())
      return TD->getName().str();
    return "(anonymous)";
  }
  if (isa<BlockDecl>(D))
    return "(block)";
  if (const auto *ND = dyn_cast<NamedDecl>(D)) {
    // The type a conversion function converts to may be qualified and
    // depend on the template arguments of its class.
    if (ND->getDeclName().getNameKind() ==
        DeclarationName::CXXConversionFunctionName)
      return "operator (conversion)";
    // The name of a function is its identifier or operator, without its
    // template arguments or parameters.
    std::string Name = ND->getDeclName().getAsString();
    if (Name.empty())
      return "(anonymous)";
    return Name;
  }
  // Linkage specifications, export declarations and the like.
  return std::nullopt;
}

/// \returns the readable name of \p D (UnsafetyScoreEntitySummary::Name).
/// It is printed here rather than with NamedDecl::getQualifiedNameAsString,
/// which prints the template arguments of the enclosing classes (and so the
/// names of the classes they are, nested or not) and, with some printing
/// policies, parameters; a name must be the same for every specialization.
std::string getReadableName(const NamedDecl *D) {
  llvm::SmallVector<std::string, 8> Parts;
  for (const Decl *X = D; X && !isa<TranslationUnitDecl>(X);
       X = cast_or_null<Decl>(X->getDeclContext()))
    if (std::optional<std::string> Part = getNamePart(X))
      Parts.push_back(std::move(*Part));
  std::reverse(Parts.begin(), Parts.end());
  return llvm::join(Parts, "::");
}

/// \returns whether \p D or a scope enclosing it is not visible outside the
/// translation unit: it has internal linkage, is in an anonymous namespace,
/// or is a specialization for, or a function of, a type that is.
bool hasInternalLinkage(const NamedDecl *D) {
  for (const Decl *X = D; X && !isa<TranslationUnitDecl>(X);
       X = cast_or_null<Decl>(X->getDeclContext())) {
    if (const auto *NS = dyn_cast<NamespaceDecl>(X)) {
      if (NS->isAnonymousNamespace())
        return true;
      continue;
    }
    const auto *ND = dyn_cast<NamedDecl>(X);
    if (!ND || !(isa<FunctionDecl, VarDecl, TagDecl>(ND)))
      continue;
    // A lambda or a local class is unique within its enclosing function,
    // whose linkage decides.
    if (ND->getParentFunctionOrMethod())
      continue;
    if (!ND->isExternallyVisible())
      return true;
  }
  return false;
}

/// Finds the functions named in code that is not evaluated at run time, e.g.
/// the initializer of a constexpr variable, where they may still be named
/// to take their address.
class FunctionReferenceFinder : public ConstDynamicRecursiveASTVisitor {
public:
  explicit FunctionReferenceFinder(
      llvm::function_ref<void(const FunctionDecl *)> Found)
      : Found(Found) {
    ShouldVisitTemplateInstantiations = true;
  }

  bool VisitCallExpr(const CallExpr *Call) override {
    Callees.insert(getCalleeReference(Call->getCallee()));
    return true;
  }
  bool VisitDeclRefExpr(const DeclRefExpr *E) override { return visit(E); }
  bool VisitMemberExpr(const MemberExpr *E) override { return visit(E); }

  // A lambda may be converted to a function pointer, or called, where
  // nothing shows it; its body is code of its own.
  bool TraverseLambdaExpr(const LambdaExpr *L) override {
    if (const FunctionTemplateDecl *Template = L->getDependentCallOperator())
      for (const FunctionDecl *Spec : Template->specializations())
        Found(Spec);
    else
      Found(L->getCallOperator());
    for (const Expr *Init : L->capture_inits())
      if (!TraverseStmt(Init))
        return false;
    return true;
  }

private:
  bool visit(const Expr *E) {
    if (const FunctionDecl *FD = getNamedFunction(E); FD && !Callees.count(E))
      Found(FD);
    return true;
  }

  llvm::function_ref<void(const FunctionDecl *)> Found;
  llvm::DenseSet<const Expr *> Callees;
};

/// \returns whether \p FD is the call operator of a type-erased callable,
/// as `std::function`, whose callee is not known.
bool isTypeErasedCall(const FunctionDecl *FD) {
  const auto *MD = dyn_cast<CXXMethodDecl>(FD);
  if (!MD || MD->getOverloadedOperator() != OO_Call)
    return false;
  const CXXRecordDecl *RD = MD->getParent();
  if (lifetimes::isStdCallableWrapperType(RD))
    return true;
  return RD->isInStdNamespace() && RD->getIdentifier() &&
         llvm::is_contained({"copyable_function", "function_ref"},
                            RD->getName());
}

/// \returns whether a value of type \p T is a pointer to an object, or a
/// reference to one.
bool isPointerLike(QualType T) {
  if (const auto *Ref = T->getAs<ReferenceType>())
    T = Ref->getPointeeType();
  return T->isObjectPointerType();
}

bool isLambdaCallOperator(const FunctionDecl *FD) {
  const auto *MD = dyn_cast<CXXMethodDecl>(FD);
  return MD && MD->getParent()->isLambda() &&
         MD->getOverloadedOperator() == OO_Call;
}

/// \returns whether a parameter of type \p T may carry what a caller-only
/// obligation of the function depends on (see isCallerOnly): a pointer (to an
/// object, to a function, or a block pointer, which a cast may reinterpret),
/// an object a reference designates, a class or union (which may hold
/// pointers, or be a union whose active member the caller chose), a member
/// pointer, or an integer wide enough to hold a pointer that may be
/// converted to one. Obligations that only depend on other parameters (a
/// `bool`, an `int`, a `double`) are charged in the body: converting such a
/// value to a pointer is not something a caller can make safe.
bool mayCarry(QualType T, const ASTContext &Ctx) {
  if (T->isReferenceType())
    return true;
  T = T.getCanonicalType();
  if (T->isAnyPointerType() || T->isBlockPointerType() ||
      T->isMemberPointerType() || T->isRecordType())
    return true;
  return T->isIntegralOrEnumerationType() && !T->isBooleanType() &&
         Ctx.getIntWidth(T) >=
             Ctx.getTargetInfo().getPointerWidth(LangAS::Default);
}

/// \returns whether a parameter of type \p T passes an address: a pointer or
/// a reference.
bool passesAddress(QualType T) {
  return T->isReferenceType() || T->isAnyPointerType() ||
         T->isBlockPointerType();
}

/// \returns whether \p FD may export obligations about the object it is
/// called on (ImplicitObjectParam): it is a method or a constructor, but not
/// a destructor, whose calls are implicit, nor the call operator of a lambda,
/// whose `this` is a capture.
bool exportsForObject(const FunctionDecl *FD) {
  const auto *MD = dyn_cast<CXXMethodDecl>(FD);
  return MD && MD->isImplicitObjectMemberFunction() &&
         !isa<CXXDestructorDecl>(MD) && !MD->getParent()->isLambda();
}

/// \returns whether \p FD may export obligations: it has a parameter that
/// may carry what a caller-only obligation depends on (mayCarry), may export
/// obligations about the object it is called on (exportsForObject), is
/// annotated `[[clang::unsafe_buffer_usage]]`, or is the call operator of a
/// lambda, whose captures may be what it dereferences.
bool mayExport(const FunctionDecl *FD) {
  const ASTContext &Ctx = FD->getASTContext();
  return FD->hasAttr<UnsafeBufferUsageAttr>() || isLambdaCallOperator(FD) ||
         exportsForObject(FD) ||
         llvm::any_of(FD->parameters(), [&](const ParmVarDecl *P) {
           return mayCarry(P->getType(), Ctx);
         });
}

/// \returns the value of the argument \p Arg, or of the pointer it
/// designates if it is bound to a reference to a pointer.
const Expr *getArgumentValue(const Expr *Arg) {
  Arg = Arg->IgnoreParens();
  if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(Arg))
    Arg = MTE->getSubExpr()->IgnoreParens();
  return Arg;
}

/// Finds what code in system headers may call outside system headers.
class SystemCodeScanner {
public:
  explicit SystemCodeScanner(const SourceManager &SM) : SM(SM) {}

  /// \returns the functions outside system headers that may export
  /// obligations (see mayExport) and that the function \p FD of a system
  /// header (or an implicit function) calls or names, directly or through
  /// other such functions.
  const llvm::SmallVector<const FunctionDecl *, 4> &
  reach(const FunctionDecl *FD) {
    auto [It, Inserted] = Reached.try_emplace(FD);
    if (!Inserted)
      return It->second;
    llvm::SmallVector<const FunctionDecl *, 4> Result;
    llvm::SmallPtrSet<const FunctionDecl *, 16> Visited{FD};
    llvm::SmallSetVector<const FunctionDecl *, 4> Found;
    llvm::SmallVector<const FunctionDecl *, 16> Worklist{FD};
    while (!Worklist.empty()) {
      const Edges &E = scan(Worklist.pop_back_val());
      Found.insert_range(E.User);
      for (const FunctionDecl *System : E.System)
        if (Visited.insert(System).second)
          Worklist.push_back(System);
    }
    Result.assign(Found.begin(), Found.end());
    return Reached[FD] = std::move(Result);
  }

  bool isSystem(const Decl *D) const {
    return SM.isInSystemHeader(D->getLocation());
  }

private:
  struct Edges {
    llvm::SmallVector<const FunctionDecl *, 4> User;
    llvm::SmallVector<const FunctionDecl *, 4> System;
  };

  class Finder : public ConstDynamicRecursiveASTVisitor {
  public:
    Finder(SystemCodeScanner &S, Edges &Out) : S(S), Out(Out) {
      ShouldVisitImplicitCode = true;
    }
    bool VisitCallExpr(const CallExpr *Call) override {
      add(Call->getDirectCallee());
      return true;
    }
    bool VisitCXXConstructExpr(const CXXConstructExpr *E) override {
      add(E->getConstructor());
      return true;
    }
    bool VisitDeclRefExpr(const DeclRefExpr *E) override {
      add(dyn_cast<FunctionDecl>(E->getDecl()));
      return true;
    }
    bool VisitMemberExpr(const MemberExpr *E) override {
      add(dyn_cast<FunctionDecl>(E->getMemberDecl()));
      return true;
    }

  private:
    void add(const FunctionDecl *FD) {
      if (!FD)
        return;
      // An implicit function (a defaulted assignment, say) has no summary:
      // what it calls is followed as for a system function.
      if (!S.isSystem(FD) && !FD->isImplicit()) {
        if (mayExport(FD))
          Out.User.push_back(FD);
        return;
      }
      if (const FunctionDecl *Def = FD->getDefinition())
        Out.System.push_back(Def);
    }
    SystemCodeScanner &S;
    Edges &Out;
  };

  const Edges &scan(const FunctionDecl *FD) {
    auto [It, Inserted] = Scanned.try_emplace(FD);
    if (Inserted)
      if (const FunctionDecl *Def = FD->getDefinition();
          Def && Def->doesThisDeclarationHaveABody()) {
        Edges E;
        Finder(*this, E).TraverseDecl(Def);
        Scanned[FD] = std::move(E);
      }
    return Scanned[FD];
  }

  const SourceManager &SM;
  llvm::DenseMap<const FunctionDecl *, Edges> Scanned;
  llvm::DenseMap<const FunctionDecl *,
                 llvm::SmallVector<const FunctionDecl *, 4>>
      Reached;
};

/// \returns how many levels of indirection a value of type \p T has:
/// pointers to objects, references, and views (gsl::Pointer types), and
/// those of the elements of arrays and of the fields and bases of the
/// classes it holds or points to. What a view refers to, an incomplete
/// class holds, or a class holds that holds itself again through pointers,
/// counts as one more.
unsigned
getIndirectionLevels(QualType T, const ASTContext &Ctx,
                     llvm::SmallPtrSetImpl<const RecordDecl *> &Visiting) {
  unsigned Levels = 0;
  while (true) {
    if (const auto *Ref = T->getAs<ReferenceType>()) {
      T = Ref->getPointeeType();
      ++Levels;
    } else if (T->isObjectPointerType()) {
      T = T->getPointeeType();
      ++Levels;
    } else if (const ArrayType *AT = Ctx.getAsArrayType(T)) {
      T = AT->getElementType();
    } else {
      break;
    }
  }
  if (lifetimes::isGslPointerType(T))
    return Levels + 1;
  const RecordDecl *RD = T->getAsRecordDecl();
  if (!RD)
    return Levels;
  RD = RD->getDefinition();
  if (!RD || !Visiting.insert(RD).second)
    return Levels + 1;
  for (const FieldDecl *F : RD->fields())
    Levels += getIndirectionLevels(F->getType(), Ctx, Visiting);
  if (const auto *CRD = dyn_cast<CXXRecordDecl>(RD))
    for (const CXXBaseSpecifier &B : CRD->bases())
      Levels += getIndirectionLevels(B.getType(), Ctx, Visiting);
  Visiting.erase(RD);
  return Levels;
}

/// Collects the obligations of one contributor.
class ObligationCollector : public ConstDynamicRecursiveASTVisitor {
  /// An argument of a call, as it is known while traversing.
  struct PendingArgument {
    const Expr *Arg;
    /// The parameter it initializes, and its type.
    unsigned Param;
    QualType ParamType;
    /// Whether passing null stops the program.
    bool TrapsOnNull;
  };
  /// A call recorded in Out.Calls, whose arguments are yet to be decided.
  struct PendingCall {
    /// Its index in Out.Calls.
    size_t Index = 0;
    /// The call or construction.
    const Expr *Call = nullptr;
    const Expr *FullExpression = nullptr;
    /// Whether it is in a default argument or block.
    bool EmittedElsewhere = false;
    llvm::SmallVector<PendingArgument, 4> Args;
    /// The object a method is called on, if the callee may export
    /// obligations about it (exportsForObject): a pointer (`p->f()`), or the
    /// object (`o.f()`, `o + 1`).
    const Expr *Object = nullptr;
    /// Whether it constructs a base or member of the object the contributor,
    /// a constructor, constructs, or delegates to another constructor.
    bool ConstructsThis = false;
  };

public:
  ObligationCollector(
      ASTContext &Ctx, TrapOracle &Traps, LibraryChecks &Library,
      SafeBuffersModel &SafeBuffers, LifetimeSafetyModel &Lifetimes,
      SaferCppModel &SaferCpp, SystemCodeScanner &System,
      NullabilityModel &Nullability,
      llvm::function_ref<std::optional<EntityId>(const NamedDecl *)> AddEntity,
      UnsafetyScoreEntitySummary &Out)
      : Ctx(Ctx), SM(Ctx.getSourceManager()), Traps(Traps), Library(Library),
        SafeBuffers(SafeBuffers), Lifetimes(Lifetimes), SaferCpp(SaferCpp),
        System(System), Nullability(Nullability), AddEntity(AddEntity),
        Out(Out) {
    ShouldVisitTemplateInstantiations = true;
    ShouldVisitImplicitCode = false;
  }

  /// Completes the summary once every declaration of the contributor is
  /// collected.
  void finish() {
    Out.AddressTaken.assign(AddressTaken.begin(), AddressTaken.end());
    Out.Views.assign(Views.begin(), Views.end());
    Out.OpenNonNull.assign(OpenNonNull.begin(), OpenNonNull.end());
    if (!Out.NameFile && NameDecl)
      if (std::optional<FileLocation> L = locate(NameDecl->getLocation()))
        Out.NameFile = L->File;
  }

  void collect(const NamedDecl *Contributor) {
    // The standard library and other system headers are not the code being
    // scored; their preconditions are charged where they are used.
    if (SM.isInSystemHeader(Contributor->getLocation()))
      return;
    // A local variable is charged in its enclosing function.
    if (const auto *VD = dyn_cast<VarDecl>(Contributor);
        VD && VD->isLocalVarDecl())
      return;
    const auto *FD = dyn_cast<FunctionDecl>(Contributor);
    if (FD && FD->isImmediateFunction())
      return;
    Root = Contributor;
    if (Out.ReadableName.empty()) {
      Out.ReadableName = getReadableName(Contributor);
      Out.Internal = hasInternalLinkage(Contributor);
    }
    // The declaration whose file names the contributor: a definition if
    // there is one.
    if (!NameDecl || isDefinition(Contributor))
      NameDecl = Contributor;
    if (FD && FD->doesThisDeclarationHaveABody()) {
      addDefinition(FD);
      // Its returns are converted as it (or a method it overrides) is seen
      // here; a constructor writes the fields of its class.
      for (const FunctionDecl *F : NullabilityModel::withOverridden(*FD))
        noteView(F);
      if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(FD))
        noteRecordViews(Ctor->getParent());
    }
    if (const auto *RD = dyn_cast<RecordDecl>(Contributor);
        RD && RD->isThisDeclarationADefinition() && isOpen(RD))
      for (const FieldDecl *F : RD->fields())
        addOpenDeclaration(F);
    if (const auto *RD = dyn_cast<CXXRecordDecl>(Contributor);
        RD && RD->isThisDeclarationADefinition() && isOwnerClass(RD))
      if (std::optional<FileLocation> L = locate(RD->getLocation()))
        Out.OwnerInvariant = {L->File, L->Line, L->Column, L->Expansion};
    if (const auto *VD = dyn_cast<VarDecl>(Contributor);
        VD && VD->isThisDeclarationADefinition() != VarDecl::DeclarationOnly &&
        isOpen(VD))
      addOpenDeclaration(VD);
    Traps.enter(Contributor);
    Nullability.enterContributor(Contributor);
    OwnParams.clear();
    NullObligations.clear();
    LifetimeObligations.clear();
    BoundsObligations.clear();
    CastObligations.clear();
    UnionObligations.clear();
    UnionWrites.clear();
    FullExpressionOf.clear();
    CallOn.clear();
    PendingCalls.clear();
    ThisConstructions.clear();
    EscapedFunctions.clear();
    ReturnContext = FD;
    // Constructors and destructors run while the fields may not hold what
    // the class owns, and a coroutine may resume once the object is gone. A
    // class of a system header is not trusted for what the scored code
    // defines for it (nor could a report locate it).
    Owner = nullptr;
    OwnerId.reset();
    if (const auto *MD = dyn_cast_or_null<CXXMethodDecl>(FD);
        MD && MD->isInstance() &&
        !isa<CXXConstructorDecl, CXXDestructorDecl>(MD) &&
        !isa_and_nonnull<CoroutineBodyStmt>(MD->getBody()) &&
        isOwnerClass(MD->getParent()) && !System.isSystem(MD->getParent()))
      if ((OwnerId = AddEntity(MD->getParent())))
        Owner = MD->getParent();
    if (const auto *Ctor = dyn_cast_or_null<CXXConstructorDecl>(FD))
      for (const CXXCtorInitializer *Init : Ctor->inits())
        if (const auto *Construct =
                dyn_cast<CXXConstructExpr>(Init->getInit()->IgnoreImplicit()))
          ThisConstructions.insert(Construct);
    size_t FirstObligation = Out.Obligations.size();
    TraverseDecl(Contributor);
    // The initializers Sema adds (of bases and members a constructor does
    // not initialize itself) make calls too. Those of default member
    // initializers are charged to the class.
    if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(Contributor)) {
      for (const CXXCtorInitializer *Init : Ctor->inits())
        if (!Init->isWritten())
          TraverseStmt(Init->getInit());
      if (Ctor->doesThisDeclarationHaveABody())
        addFieldInitializationConversions(*Ctor);
    }

    DereferenceSites Sites;
    for (auto [Site, Pointer, Index] : NullObligations)
      Sites.try_emplace(Site, Pointer);
    // What the calls know about their pointer arguments, and what is known
    // about the pointers the Null obligations are about.
    llvm::SmallVector<const Expr *> Values;
    llvm::SmallVector<std::pair<const Expr *, const Expr *>> Borrows;
    for (const PendingCall &Call : PendingCalls)
      for (const PendingArgument &Arg : Call.Args)
        if (isPointerLike(Arg.ParamType)) {
          Values.push_back(getArgumentValue(Arg.Arg));
          if (!Call.EmittedElsewhere)
            Borrows.push_back({Call.Call, Arg.Arg});
        }
    for (auto [Site, Pointer, Index] : NullObligations)
      Values.push_back(Pointer);
    // What is known without relying on declarations other translation units
    // see decides the calls' arguments; what relies on them is conditional
    // on all of them (those the analysis may have used).
    std::vector<EntityId> Assumed;
    auto RelyOn = [&](const Expr *E) { return declaredNonNull(E, Assumed); };
    NonNullResults Relying = analyzeNonNull(FD, Sites, Values, Ctx, RelyOn);
    Assumed = sortUnique(std::move(Assumed));
    NonNullResults NonNull =
        Assumed.empty()
            ? Relying
            : analyzeNonNull(FD, Sites, Values, Ctx, [this](const Expr *E) {
                return Nullability.isDeclaredNonNull(E);
              });
    for (auto [Site, Pointer, Index] : NullObligations) {
      Obligation &O = Out.Obligations[Index];
      if (NonNull.Dereferences.contains(Site) ||
          NonNull.Values.contains(Pointer)) {
        O.By = Mechanism::KnownNonNull;
        O.Assumes.clear();
      } else if (O.By == Mechanism::None && !Assumed.empty() &&
                 (Relying.Dereferences.contains(Site) ||
                  Relying.Values.contains(Pointer))) {
        O.By = Mechanism::KnownNonNull;
        O.Assumes = Assumed;
      }
    }
    ParameterOrigins Origins(FD);
    if (!FD) {
      finishCalls(nullptr, NonNull, nullptr, Origins);
      return;
    }
    // The pointer nullability model only decides the conversions (whose site
    // is the value converted) that nothing else does: it does not follow
    // null checks, which is what decides dereferences.
    llvm::SmallVector<const Expr *> Undecided;
    for (auto [Site, Pointer, Index] : NullObligations)
      if (Site == Pointer && Out.Obligations[Index].By == Mechanism::None)
        Undecided.push_back(flowQuery(Pointer));
    if (!Undecided.empty()) {
      Assumed.clear();
      llvm::DenseSet<const Expr *> Proven =
          proveNonNullByFlow(*FD, Undecided, Nullability, Ctx, RelyOn);
      Assumed = sortUnique(std::move(Assumed));
      for (auto [Site, Pointer, Index] : NullObligations)
        if (Site == Pointer && Out.Obligations[Index].By == Mechanism::None &&
            Proven.contains(flowQuery(Pointer))) {
          Out.Obligations[Index].By = Mechanism::FlowNullability;
          Out.Obligations[Index].Assumes = Assumed;
        }
    }
    if (Out.Definition)
      addTrustedParams(*FD, FirstObligation);

    Sites.clear();
    for (auto [Site, Pointer, Index] : LifetimeObligations)
      Sites.try_emplace(Site, Pointer);
    const LifetimeProofs &Proven = Lifetimes.findProven(*FD, Sites, Borrows);
    for (auto [Site, Pointer, Index] : LifetimeObligations)
      if (Proven.Dereferences.contains(Site))
        Out.Obligations[Index].By = Mechanism::LifetimeSafety;

    // What WebKit's checkers would decide matters only for what nothing
    // else decides.
    for (auto [Site, Pointer, Index] : LifetimeObligations)
      if (Out.Obligations[Index].By == Mechanism::None)
        SaferCpp.decide(
            *FD,
            {Site, Pointer, FullExpressionOf.lookup(Site), CallOn.lookup(Site)},
            Out.Obligations[Index]);

    // What proves an obligation is preferred to trusting an owner class.
    for (size_t I = FirstObligation; I < Out.Obligations.size(); ++I)
      if (Out.Obligations[I].By != Mechanism::OwnerInvariant)
        Out.Obligations[I].Trusts.reset();

    exportObligations(*FD, Origins, FirstObligation);
    finishCalls(FD, NonNull, &Proven, Origins);
  }

  // Tracks the full-expression being traversed: an expression whose parent
  // is not an expression.
  bool TraverseStmt(const Stmt *S) override {
    if (!S)
      return true;
    const Expr *Saved = FullExpression;
    if (!isa<Expr>(S))
      FullExpression = nullptr;
    else if (!FullExpression)
      FullExpression = cast<Expr>(S);
    bool Result = ConstDynamicRecursiveASTVisitor::TraverseStmt(S);
    FullExpression = Saved;
    return Result;
  }

  bool TraverseDecl(const Decl *D) override {
    if (!D)
      return true;
    // Nested functions, records and global variables (static data members)
    // are contributors of their own. Blocks are not, so they are charged to
    // the enclosing contributor.
    if (D != Root) {
      if (isa<FunctionDecl, RecordDecl, VarTemplateDecl>(D))
        return true;
      if (const auto *VD = dyn_cast<VarDecl>(D);
          VD && !VD->isLocalVarDeclOrParm())
        return true;
    }
    if (const auto *VD = dyn_cast<VarDecl>(D);
        VD && isConstantInitialized(VD)) {
      addVarInitializationConversions(VD);
      return findFunctionReferences(VD->getInit());
    }
    // The Safe Buffers model reports the operations of the contributor, and
    // of the blocks and default member initializers that are charged to it,
    // before they are visited.
    if (D == Root || isa<BlockDecl, FieldDecl>(D))
      SafeBuffers.analyze(D);
    return ConstDynamicRecursiveASTVisitor::TraverseDecl(D);
  }

  // Default arguments are emitted where the function is called, and blocks
  // in functions of their own.
  bool TraverseParmVarDecl(const ParmVarDecl *D) override {
    // A default argument is traversed in the declaration that writes it, so
    // it is collected once however many redeclarations there are.
    if (D->hasInheritedDefaultArg())
      return true;
    ++EmittedElsewhere;
    // A default argument declared non-null is converted where it is written.
    if (D->hasDefaultArg() && !D->hasUninstantiatedDefaultArg() &&
        !D->hasUnparsedDefaultArg()) {
      const auto *Fn = dyn_cast<FunctionDecl>(D->getDeclContext());
      bool Required = Fn ? Nullability.requiresNonNullArgument(
                               *Fn, D->getFunctionScopeIndex())
                         : NullabilityModel::isNonNullPointer(D->getType());
      addStoreConversions(D->getDefaultArg(), D->getType(), Required,
                          /*MayTrap=*/false);
    }
    bool Result = ConstDynamicRecursiveASTVisitor::TraverseParmVarDecl(D);
    --EmittedElsewhere;
    return Result;
  }
  // A block that is not called at once may be called where its type does not
  // say what its parameters are (as `void *`, as an Objective-C object, by
  // code that is not scored), as a lambda may: its parameters declared
  // non-null are charged where it is created.
  bool VisitBlockExpr(const BlockExpr *E) override {
    if (!BlocksCalledAtOnce.contains(E))
      for (const ParmVarDecl *P : E->getBlockDecl()->parameters())
        if (Nullability.trustsParam(P) ||
            Nullability.nonNullBelow(P->getType()))
          add(ObligationCategory::Null, E->getCaretLocation());
    return true;
  }

  bool TraverseBlockDecl(const BlockDecl *D) override {
    ++EmittedElsewhere;
    const Decl *SavedReturnContext = ReturnContext;
    ReturnContext = D;
    bool Result = ConstDynamicRecursiveASTVisitor::TraverseBlockDecl(D);
    ReturnContext = SavedReturnContext;
    --EmittedElsewhere;
    return Result;
  }

  // The body of a lambda belongs to its call operator, which is a contributor
  // of its own. Only the captures are initialized where the lambda appears.
  bool TraverseLambdaExpr(const LambdaExpr *L) override {
    // A lambda that is not called at once may be called anywhere.
    if (!CalledAtOnce.contains(L))
      addCallOperators(L->getLambdaClass(), L->getBeginLoc());
    for (const Expr *Init : L->capture_inits())
      if (!TraverseStmt(Init))
        return false;
    return true;
  }

  // An implicit loop copying an array (into a lambda capture or a structured
  // binding) stays within the bounds of the array.
  bool TraverseArrayInitLoopExpr(const ArrayInitLoopExpr *E) override {
    addImplicitCalls(E->getSubExpr());
    return TraverseStmt(E->getCommonExpr()->getSourceExpr());
  }

  // Implicit code is not traversed, but the functions it calls are noted:
  // those of the iteration of a range-based for, of the promise and the
  // awaiters of a coroutine, and of a tuple-like structured binding.
  bool TraverseCXXForRangeStmt(const CXXForRangeStmt *S) override {
    addImplicitCalls(S->getBeginStmt());
    addImplicitCalls(S->getEndStmt());
    addImplicitCalls(S->getCond());
    addImplicitCalls(S->getInc());
    return ConstDynamicRecursiveASTVisitor::TraverseCXXForRangeStmt(S);
  }
  bool TraverseCoroutineBodyStmt(const CoroutineBodyStmt *S) override {
    addImplicitCalls(S, S->getBody());
    return ConstDynamicRecursiveASTVisitor::TraverseCoroutineBodyStmt(S);
  }
  bool VisitCoroutineSuspendExpr(const CoroutineSuspendExpr *E) override {
    for (const Stmt *Implicit :
         {E->getReadyExpr(), E->getSuspendExpr(), E->getResumeExpr()})
      addImplicitCalls(Implicit);
    if (const auto *Common = dyn_cast<OpaqueValueExpr>(E->getCommonExpr()))
      addImplicitCalls(Common->getSourceExpr(), E->getOperand());
    return true;
  }
  bool VisitBindingDecl(const BindingDecl *B) override {
    if (const VarDecl *Holding = B->getHoldingVar())
      addImplicitCalls(Holding->getInit());
    return true;
  }

  // Unevaluated operands and constant expressions cannot have undefined
  // behavior at run time.
  bool TraverseDecltypeTypeLoc(DecltypeTypeLoc, bool) override { return true; }
  bool TraverseTypeOfExprTypeLoc(TypeOfExprTypeLoc, bool) override {
    return true;
  }
  bool TraverseConstantArrayTypeLoc(ConstantArrayTypeLoc TL, bool) override {
    return TraverseTypeLoc(TL.getElementLoc());
  }
  // The parameters are traversed for their default arguments, but the
  // exception specification is a constant expression.
  bool TraverseFunctionProtoTypeLoc(FunctionProtoTypeLoc TL, bool) override {
    for (const ParmVarDecl *Param : TL.getParams())
      if (!TraverseDecl(Param))
        return false;
    return TraverseTypeLoc(TL.getReturnLoc());
  }
  bool TraverseTemplateArgumentLoc(const TemplateArgumentLoc &TAL) override {
    if (TAL.getArgument().getKind() == TemplateArgument::Expression)
      return findFunctionReferences(TAL.getSourceExpression());
    if (TAL.getArgument().getKind() == TemplateArgument::Declaration)
      if (const auto *Fn =
              dyn_cast<FunctionDecl>(TAL.getArgument().getAsDecl()))
        addAddressTaken(Fn);
    return true;
  }
  bool TraverseStaticAssertDecl(const StaticAssertDecl *) override {
    return true;
  }
  bool
  TraverseUnaryExprOrTypeTraitExpr(const UnaryExprOrTypeTraitExpr *) override {
    return true;
  }
  bool TraverseCXXNoexceptExpr(const CXXNoexceptExpr *) override {
    return true;
  }
  bool TraverseCXXTypeidExpr(const CXXTypeidExpr *E) override {
    return !E->isPotentiallyEvaluated() ||
           ConstDynamicRecursiveASTVisitor::TraverseCXXTypeidExpr(E);
  }
  bool TraverseRequiresExpr(const RequiresExpr *) override { return true; }
  bool TraverseConceptSpecializationExpr(
      const ConceptSpecializationExpr *) override {
    return true;
  }
  bool TraverseConstantExpr(const ConstantExpr *E) override {
    return findFunctionReferences(E);
  }
  bool TraverseGenericSelectionExpr(const GenericSelectionExpr *E) override {
    if (E->isResultDependent())
      return true;
    return TraverseStmt(E->getResultExpr());
  }
  bool TraverseCallExpr(const CallExpr *E) override {
    if (E->getBuiltinCallee() == Builtin::BI__builtin_constant_p)
      return true;
    return ConstDynamicRecursiveASTVisitor::TraverseCallExpr(E);
  }

  // Only one branch of `if constexpr` and of `if consteval` runs at run time.
  bool TraverseIfStmt(const IfStmt *S) override {
    if (S->isConsteval())
      return TraverseStmt(S->isNegatedConsteval() ? S->getThen()
                                                  : S->getElse());
    std::optional<const Stmt *> Taken = S->getNondiscardedCase(Ctx);
    if (!Taken)
      return ConstDynamicRecursiveASTVisitor::TraverseIfStmt(S);
    return TraverseStmt(S->getInit()) && TraverseStmt(*Taken);
  }

  bool VisitUnaryOperator(const UnaryOperator *UO) override {
    const Expr *Sub = UO->getSubExpr();
    SourceLocation Loc = UO->getOperatorLoc();
    switch (UO->getOpcode()) {
    case UO_AddrOf: {
      // In C, `&*p` and `&p[i]` do not access the object.
      const Expr *Operand = Sub->IgnoreParens();
      if (!Ctx.getLangOpts().CPlusPlus &&
          (isa<ArraySubscriptExpr>(Operand) ||
           (isa<UnaryOperator>(Operand) &&
            cast<UnaryOperator>(Operand)->getOpcode() == UO_Deref)))
        NotAccessed.insert(Operand);
      break;
    }
    case UO_Deref:
      // The null sanitizer checks `*p` where it is loaded or stored.
      if (Sub->getType()->isObjectPointerType() && !isArray(Sub) &&
          !isThis(Sub))
        addDereference(UO, Sub, Loc,
                       LoadedOrStored.contains(UO) &&
                           isCheckedAccess(UO->getType()) &&
                           trappedBy(SanitizerKind::Null, Loc));
      break;
    case UO_PreInc:
    case UO_PreDec:
    case UO_PostInc:
    case UO_PostDec: {
      QualType T = Sub->getType();
      if (T->isObjectPointerType()) {
        addBounds(UO, Loc, Mechanism::None, Sub);
        break;
      }
      // An operand narrower than int is incremented after promotion and
      // converted back, which does not overflow.
      if (!T->isSignedIntegerType())
        break;
      unsigned Computation =
          std::max(Ctx.getIntWidth(T), Ctx.getIntWidth(Ctx.IntTy));
      if (signedWidth(Sub) >= Computation)
        addOverflow(Loc, T);
      break;
    }
    case UO_Minus:
      if (UO->getType()->isSignedIntegerType() &&
          signedWidth(Sub) >= Ctx.getIntWidth(UO->getType()))
        addOverflow(Loc, UO->getType());
      break;
    default:
      break;
    }
    return true;
  }

  bool VisitBinaryOperator(const BinaryOperator *BO) override {
    const Expr *LHS = BO->getLHS();
    const Expr *RHS = BO->getRHS();
    // The type the operation is computed in, after promotions and the usual
    // arithmetic conversions.
    QualType Computation = BO->getType();
    if (BO->isAssignmentOp())
      noteAccess(LHS);
    if (BO->getOpcode() == BO_Assign) {
      noteUnionWrite(LHS);
      // Code generation checks a built-in assignment to a pointer declared
      // non-null, unless Objective-C ownership manages it.
      addStoreConversions(RHS, LHS->getType(),
                          NullabilityModel::isNonNullPointer(LHS->getType()),
                          LHS->getType().getObjCLifetime() ==
                              Qualifiers::OCL_None,
                          BO->getOperatorLoc());
    }
    if (const auto *CAO = dyn_cast<CompoundAssignOperator>(BO)) {
      Computation = CAO->getComputationResultType();
      // The result is converted back to the type of the left-hand side.
      if (Computation->isRealFloatingType() && LHS->getType()->isIntegerType())
        addConversion(BO->getOperatorLoc());
    }
    bool IsSigned = Computation->isSignedIntegerType();
    unsigned Width = IsSigned ? Ctx.getIntWidth(Computation) : 0;
    SourceLocation Loc = BO->getOperatorLoc();

    switch (BO->getOpcode()) {
    case BO_Add:
    case BO_Sub:
    case BO_AddAssign:
    case BO_SubAssign:
      if (LHS->getType()->isObjectPointerType() ||
          RHS->getType()->isObjectPointerType())
        addBounds(BO, Loc, arithmeticStaysInArray(BO), offsetPointer(BO));
      else if (IsSigned &&
               std::max(signedWidth(LHS), signedWidth(RHS)) >= Width)
        addOverflow(Loc, Computation, BO);
      break;
    case BO_Mul:
    case BO_MulAssign:
      if (IsSigned && signedWidth(LHS) + signedWidth(RHS) > Width)
        addOverflow(Loc, Computation, BO);
      break;
    case BO_Div:
    case BO_Rem:
    case BO_DivAssign:
    case BO_RemAssign:
      if (!Computation->isIntegerType())
        break;
      {
        std::optional<llvm::APSInt> Divisor = constantValue(RHS);
        if (!Divisor || Divisor->isZero())
          add(ObligationCategory::DivByZero, Loc,
              trappedBy(SanitizerKind::IntegerDivideByZero, Loc)
                  ? Mechanism::Sanitizer
                  : Mechanism::None);
        // INT_MIN / -1 overflows.
        if (IsSigned && signedWidth(LHS) >= Width &&
            (Divisor ? Divisor->isAllOnes() && Divisor->isSigned()
                     : RHS->IgnoreParenImpCasts()
                           ->getType()
                           ->isSignedIntegerOrEnumerationType()))
          // -ftrapv does not check division.
          add(ObligationCategory::Overflow, Loc,
              trappedBySignedOverflowCheck(Computation, Loc, BO)
                  ? Mechanism::Sanitizer
                  : Mechanism::None);
        break;
      }
    case BO_Shl:
    case BO_Shr:
    case BO_ShlAssign:
    case BO_ShrAssign:
      if (Computation->isIntegerType() && mayShiftBadly(BO, Computation)) {
        // Only a signed left shift before C++20 checks the shifted value,
        // which -fwrapv drops.
        bool ChecksBase =
            (BO->getOpcode() == BO_Shl || BO->getOpcode() == BO_ShlAssign) &&
            Computation->isSignedIntegerType() &&
            !Ctx.getLangOpts().CPlusPlus20;
        SanitizerMask Kinds = SanitizerKind::ShiftExponent;
        if (ChecksBase)
          Kinds |= SanitizerKind::ShiftBase;
        add(ObligationCategory::Shift, Loc,
            !(ChecksBase && Ctx.getLangOpts().isSignedOverflowDefined()) &&
                    trappedBy(Kinds, Loc)
                ? Mechanism::Sanitizer
                : Mechanism::None);
      }
      break;
    case BO_PtrMemI:
      if (!isThis(LHS))
        addDereference(BO, LHS, Loc, /*Trapped=*/false);
      [[fallthrough]];
    case BO_PtrMemD: {
      // The member pointer may be null.
      add(ObligationCategory::Null, Loc);
      QualType Object = BO->getOpcode() == BO_PtrMemI
                            ? LHS->getType()->getPointeeType()
                            : LHS->getType();
      if (const auto *MPT = RHS->getType()->getAs<MemberPointerType>();
          MPT && MPT->isMemberDataPointer() && Object->isUnionType())
        addUnionRead(BO, Loc);
      break;
    }
    default:
      break;
    }
    return true;
  }

  bool VisitArraySubscriptExpr(const ArraySubscriptExpr *E) override {
    const Expr *Base = E->getBase();
    if (!Base->getType()->isObjectPointerType())
      return true;
    SourceLocation Loc = E->getRBracketLoc();
    Mechanism Bounds = indexesWithinArray(Base, E->getIdx(), /*Negate=*/false);
    // The bounds sanitizer checks indexing into an array of known size where
    // the element is loaded or stored (elsewhere it allows one past the
    // end), but not into one that may be a flexible array member. Code
    // generation only sees that the element is accessed when the subscript
    // is not parenthesized; nor does it for the operand of `++` and `--`.
    if (Bounds == Mechanism::None && arrayTypeOf(Base) &&
        AccessedDirectly.contains(E) &&
        !Base->IgnoreParenImpCasts()->isFlexibleArrayMemberLike(
            Ctx, Ctx.getLangOpts().getStrictFlexArraysLevel()) &&
        trappedBy(SanitizerKind::ArrayBounds, Loc))
      Bounds = Mechanism::Sanitizer;
    addBounds(E, Loc, Bounds, Base);
    // The null sanitizer checks the address of the element, which is not null
    // when a null pointer is indexed by anything but zero.
    if (!isArray(Base))
      addDereference(E, Base, Loc, /*Trapped=*/false);
    return true;
  }

  bool VisitMemberExpr(const MemberExpr *E) override {
    const Expr *Base = E->getBase();
    // Naming a static member does not access the object.
    const ValueDecl *Member = E->getMemberDecl();
    const auto *Method = dyn_cast<CXXMethodDecl>(Member);
    bool IsField = isa<FieldDecl, IndirectFieldDecl>(Member);
    noteFunctionReference(E);
    addUnionRead(E);
    if (!IsField)
      noteView(Member);
    if (!E->isArrow()) {
      // Code generation checks the base of a field access, but not that of
      // a static member, nor the object of a method call.
      if (IsField)
        noteAccess(Base);
      return true;
    }
    if ((IsField || (Method && Method->isInstance())) &&
        Base->getType()->isObjectPointerType() && !isArray(Base) &&
        !isThis(Base) && !isChargedOverloadedArrow(Base)) {
      // The null sanitizer checks the base of a field access.
      SourceLocation Loc = E->getOperatorLoc();
      addDereference(E, Base, Loc,
                     IsField &&
                         isCheckedAccess(Base->getType()->getPointeeType()) &&
                         trappedBy(SanitizerKind::Null, Loc));
    }
    return true;
  }

  // Remembers the dereference whose object a member call is called on, as
  // in `p->f()` and `(*p).f()`.
  bool VisitCXXMemberCallExpr(const CXXMemberCallExpr *Call) override {
    const auto *Callee =
        dyn_cast<MemberExpr>(Call->getCallee()->IgnoreParens());
    if (!Callee)
      return true;
    const Expr *Site = Callee;
    if (!Callee->isArrow()) {
      const auto *UO =
          dyn_cast<UnaryOperator>(Callee->getBase()->IgnoreParenImpCasts());
      if (!UO || UO->getOpcode() != UO_Deref)
        return true;
      Site = UO;
    }
    CallOn[Site] = Call;
    return true;
  }

  bool VisitCallExpr(const CallExpr *Call) override {
    // The location of an overloaded operator is that of the built-in one,
    // e.g. the `]` of a subscript, so the same template code has the same
    // keys whichever operator it instantiates with.
    const auto *Op = dyn_cast<CXXOperatorCallExpr>(Call);
    SourceLocation Loc = Op ? Op->getOperatorLoc() : Call->getExprLoc();
    addArgumentConversions(Call);
    // A trivial assignment of a union member of class type makes it the
    // active member, as a built-in assignment does; so does constructing an
    // object in its storage.
    if (Op && Op->getOperator() == OO_Equal && Op->getNumArgs() == 2)
      if (const auto *MD =
              dyn_cast_or_null<CXXMethodDecl>(Op->getDirectCallee());
          MD && MD->isTrivial())
        noteUnionWrite(Op->getArg(0));
    if (const FunctionDecl *FD = Call->getDirectCallee();
        FD && Call->getNumArgs() && FD->isInStdNamespace() &&
        FD->getIdentifier() && FD->getName() == "construct_at")
      noteUnionConstruction(Call->getArg(0));
    std::optional<unsigned> Contract;
    if (!addLibraryPrecondition(Call, Loc) &&
        addSafeBuffersObligation(Call, Loc))
      Contract = contractOf(Call->getDirectCallee());
    // The callee is named to be called, not to take its address.
    CalleeReferences.insert(getCalleeReference(Call->getCallee()));
    if (const auto *B = dyn_cast<BlockExpr>(
            Call->getCallee()->IgnoreParenImpCasts()->IgnoreImplicit()))
      BlocksCalledAtOnce.insert(B);
    if (Op && Op->getOperator() == OO_Call && Op->getNumArgs())
      if (const auto *L = dyn_cast<LambdaExpr>(Op->getArg(0)
                                                   ->IgnoreImplicit()
                                                   ->IgnoreParens()
                                                   ->IgnoreImplicit()))
        CalledAtOnce.insert(L);
    addCall(Call, Loc, Contract);
    return true;
  }

  bool VisitCXXConstructExpr(const CXXConstructExpr *Construct) override {
    addArgumentConversions(Construct);
    addDefaultConstruction(Construct);
    std::optional<unsigned> Contract;
    if (!addLibraryPrecondition(Construct, Construct->getExprLoc()) &&
        addSafeBuffersObligation(Construct, Construct->getExprLoc()))
      Contract = contractOf(Construct->getConstructor());
    addConstruction(Construct, Contract);
    return true;
  }

  bool VisitDeclRefExpr(const DeclRefExpr *E) override {
    noteFunctionReference(E);
    // The fields of a class are recorded with it.
    if (!isa<FieldDecl>(E->getDecl()))
      noteView(E->getDecl());
    return true;
  }

  bool VisitCastExpr(const CastExpr *CE) override {
    if (CE->getCastKind() == CK_LValueToRValue)
      noteAccess(CE->getSubExpr());
    if (CE->getCastKind() == CK_FloatingToIntegral)
      addConversion(CE->getExprLoc());
    // In C, a `void *` converts to any object pointer implicitly, as
    // `static_cast` converts it in C++.
    if (isa<ImplicitCastExpr>(CE) && !ExplicitCastSteps.contains(CE) &&
        CE->getCastKind() == CK_BitCast && isUncheckedCastKind(CE, Ctx))
      addCast(CE);
    // An implicit conversion to `void *`, or between pointers that differ in
    // what is declared non-null below the outer level, makes an alias. The
    // other kinds (decays, derived-to-base, null) keep what is pointed to.
    if (isa<ImplicitCastExpr>(CE) && !ExplicitCastSteps.contains(CE) &&
        (CE->getCastKind() == CK_BitCast || CE->getCastKind() == CK_NoOp ||
         CE->getCastKind() == CK_IntegralToPointer ||
         CE->getCastKind() == CK_AddressSpaceConversion ||
         CE->getCastKind() == CK_BlockPointerToObjCPointerCast ||
         CE->getCastKind() == CK_AnyPointerToBlockPointerCast))
      addAliasMismatch(CE->getSubExpr(), CE->getType(), CE->getExprLoc());
    return true;
  }

  bool VisitExplicitCastExpr(const ExplicitCastExpr *CE) override {
    // An explicit cast may be represented as a chain of implicit casts below
    // the one that is written, e.g. a C-style cast that also removes const.
    bool Unchecked = castsAwayQualifiers(CE, Ctx);
    const Expr *Written = CE->getSubExprAsWritten();
    for (const Expr *E = CE; E != Written;) {
      const auto *Step = dyn_cast<CastExpr>(E);
      if (!Step)
        break;
      ExplicitCastSteps.insert(Step);
      Unchecked = Unchecked || isUncheckedCastKind(Step, Ctx);
      E = Step->getSubExpr();
    }
    if (Unchecked)
      addCast(CE);
    // No sanitizer checks a cast to a pointer declared non-null.
    addStoreConversions(Written, CE->getTypeAsWritten(),
                        NullabilityModel::isNonNullPointer(CE->getType()),
                        /*MayTrap=*/false, CE->getExprLoc());
    return true;
  }

  // Constructing an object in the storage of a union member makes it the
  // active member.
  bool VisitCXXNewExpr(const CXXNewExpr *E) override {
    if (E->getNumPlacementArgs() == 1)
      noteUnionConstruction(E->getPlacementArg(0));
    // Pointers declared non-null that are allocated without a value (or
    // value-initialized, null) are charged; what a class or a braced list
    // initializes, where it is.
    QualType Allocated = E->getAllocatedType();
    if (!Allocated->isRecordType() && Nullability.holdsNonNull(Allocated)) {
      const Expr *Init = E->getInitializer();
      if (const auto *PLE = dyn_cast_or_null<ParenListExpr>(Init);
          PLE && PLE->getNumExprs() == 1)
        Init = PLE->getExpr(0);
      if (E->isArray() || !Init || isa<ImplicitValueInitExpr>(Init)) {
        add(ObligationCategory::Null, E->getExprLoc());
      } else if (!isa<InitListExpr, CXXConstructExpr, ParenListExpr>(Init))
        addStoreConversions(Init, Allocated, /*Required=*/true,
                            /*MayTrap=*/false);
    }
    return true;
  }

  bool VisitVarDecl(const VarDecl *VD) override {
    addVarInitializationConversions(VD);
    noteRecordViews(VD->getType());
    return true;
  }

  // Code with an object of a class, or a pointer to one, may write its
  // fields without naming them (a copy, a default construction, `memset`).
  bool VisitExpr(const Expr *E) override {
    noteRecordViews(E->getType());
    return true;
  }

  // A default member initializer is charged to the class.
  bool VisitFieldDecl(const FieldDecl *FD) override {
    if (const Expr *Init = FD->getInClassInitializer())
      addStoreConversions(Init, FD->getType(),
                          NullabilityModel::isNonNullPointer(
                              FD->getType().getNonReferenceType()),
                          /*MayTrap=*/false);
    return true;
  }

  bool VisitReturnStmt(const ReturnStmt *RS) override {
    const Expr *Value = RS->getRetValue();
    if (!Value || !ReturnContext)
      return true;
    if (const auto *FD = dyn_cast<FunctionDecl>(ReturnContext)) {
      SourceLocation Loc = Value->getExprLoc();
      if (Nullability.requiresNonNullReturn(*FD)) {
        std::vector<EntityId> TrapAssumes;
        bool Trapped = returnTraps(*FD, Loc, TrapAssumes);
        addNullConversion(Value, Loc, Trapped, TrapAssumes);
      }
      addAliasMismatch(Value, FD->getReturnType(), Loc);
      return true;
    }
    // The return type of a block, when it is written.
    const auto *BD = cast<BlockDecl>(ReturnContext);
    const TypeSourceInfo *Signature = BD->getSignatureAsWritten();
    const auto *FT =
        Signature ? Signature->getType()->getAs<FunctionType>() : nullptr;
    if (FT)
      addStoreConversions(Value, FT->getReturnType(),
                          NullabilityModel::isNonNullPointer(
                              FT->getReturnType().getNonReferenceType()),
                          /*MayTrap=*/false);
    return true;
  }

  // Only the syntactic form of a braced list is traversed; the semantic
  // form tells which member each element (or value-initialization)
  // initializes.
  bool VisitInitListExpr(const InitListExpr *E) override {
    const InitListExpr *Semantic =
        E->isSemanticForm() ? E : E->getSemanticForm();
    if (Semantic)
      addAggregateConversions(Semantic);
    return true;
  }
  bool VisitCXXParenListInitExpr(const CXXParenListInitExpr *E) override {
    if (AggregateInits.insert(E).second)
      addAggregateConversions(
          E->getType(), E->getInitExprs(), E->getArrayFiller(),
          E->getInitializedFieldInUnion(), E->getBeginLoc());
    return true;
  }

private:
  /// Notes that the glvalue \p E is loaded or stored, which code generation
  /// checks.
  void noteAccess(const Expr *E) {
    LoadedOrStored.insert(E->IgnoreParens());
    AccessedDirectly.insert(E);
  }

  void addCast(const CastExpr *CE) {
    if (add(ObligationCategory::Cast, CE->getExprLoc()))
      CastObligations.push_back({CE, Out.Obligations.size() - 1});
  }

  /// \returns \p E as it appears in the CFG: without parentheses and
  /// full-expression wrappers.
  static const Expr *asInCFG(const Expr *E) {
    return ignoreParensAndFullExprs(E);
  }

  /// \returns the expression the pointer nullability model is asked about
  /// for \p Pointer: its value before the implicit conversions to a pointer
  /// declared non-null, which the model takes to be non-null for their type.
  static const Expr *flowQuery(const Expr *Pointer) {
    const Expr *E = asInCFG(Pointer);
    while (const auto *ICE = dyn_cast<ImplicitCastExpr>(E)) {
      if (ICE->getCastKind() == CK_ArrayToPointerDecay ||
          !NullabilityModel::isNonNullPointer(ICE->getType()))
        break;
      E = asInCFG(ICE->getSubExpr());
    }
    return E;
  }

  /// Adds the Null obligation of converting the value of \p Source to a
  /// pointer declared non-null at \p Loc, unless \p Source is declared
  /// non-null too (decided by that if it relies on declarations other
  /// translation units see). \p Trapped is whether a sanitizer stops the
  /// program if it is null, provided the declarations \p TrapAssumes are
  /// non-null everywhere.
  void addNullConversion(const Expr *Source, SourceLocation Loc, bool Trapped,
                         llvm::ArrayRef<EntityId> TrapAssumes = {}) {
    if (Source->isInstantiationDependent())
      return;
    std::vector<EntityId> Assumes;
    bool Declared = declaredNonNull(Source, Assumes);
    if (Declared && Assumes.empty())
      return;
    Mechanism By = Mechanism::None;
    if (Trapped && (TrapAssumes.empty() || !Declared)) {
      By = Mechanism::Sanitizer;
      Assumes.assign(TrapAssumes.begin(), TrapAssumes.end());
    } else if (Declared) {
      By = Mechanism::DeclaredNonNull;
    }
    if (!add(ObligationCategory::Null, Loc, By))
      return;
    if (By != Mechanism::None)
      Out.Obligations.back().Assumes = sortUnique(std::move(Assumes));
    const Expr *Value = asInCFG(Source);
    NullObligations.push_back({Value, Value, Out.Obligations.size() - 1});
  }

  /// \returns \p V sorted, without duplicates.
  static std::vector<EntityId> sortUnique(std::vector<EntityId> V) {
    llvm::sort(V);
    V.erase(llvm::unique(V), V.end());
    return V;
  }

  /// Adds the entities of \p Decls to \p Assumes (and, for a parameter, that
  /// of its function, whose view says how the parameter is declared), and
  /// records how the contributor sees them. \returns false, adding none, if
  /// one has no entity: nothing can rely on it.
  bool assumeAll(llvm::ArrayRef<const NamedDecl *> Decls,
                 std::vector<EntityId> &Assumes) {
    size_t Before = Assumes.size();
    const auto *Fn = dyn_cast_or_null<FunctionDecl>(Root);
    for (const NamedDecl *D : Decls) {
      const auto *P = dyn_cast<ParmVarDecl>(D);
      const auto *Owner =
          P ? dyn_cast<FunctionDecl>(P->getDeclContext()) : nullptr;
      std::optional<EntityId> Id = AddEntity(D);
      std::optional<EntityId> OwnerId = Owner ? AddEntity(Owner) : Id;
      if (!Id || !OwnerId) {
        Assumes.erase(Assumes.begin() + Before, Assumes.end());
        return false;
      }
      Assumes.push_back(*Id);
      if (P)
        Assumes.push_back(*OwnerId);
      noteView(D);
      if (P && Fn && P->getDeclContext() == Fn)
        OwnParams.try_emplace(*Id, P->getFunctionScopeIndex());
    }
    return true;
  }

  /// \returns whether the value of \p E is declared non-null (see
  /// NullabilityModel::isDeclaredNonNull), adding to \p Assumes what that
  /// relies on.
  bool declaredNonNull(const Expr *E, std::vector<EntityId> &Assumes) {
    NullabilityModel::Assumptions Decls;
    return Nullability.isDeclaredNonNull(E, &Decls) &&
           assumeAll(Decls, Assumes);
  }

  /// Records how the contributor sees \p D (a function, or a parameter for
  /// its function; a variable; a field) if other translation units see it
  /// too (UnsafetyScoreEntitySummary::Views), with where it is declared if
  /// that view declares something non-null.
  void noteView(const NamedDecl *D) {
    if (const auto *P = dyn_cast<ParmVarDecl>(D))
      D = dyn_cast<FunctionDecl>(P->getDeclContext());
    if (!D || !isa<FunctionDecl, VarDecl, FieldDecl>(D) ||
        Nullability.reachOf(D) != NullabilityModel::Reach::External)
      return;
    D = cast<NamedDecl>(D->getCanonicalDecl());
    if (!Viewed.insert(D).second)
      return;
    std::string Shape = Nullability.viewOf(D);
    std::optional<EntityId> Id;
    if (Shape.empty() || !(Id = AddEntity(D)))
      return;
    NullabilityView V{*Id, std::move(Shape)};
    if (V.Shape.find_first_of("!#") != std::string::npos)
      if (std::optional<FileLocation> L = locate(D->getLocation()))
        V.At = DeclarationLocation{L->File, L->Line, L->Column, L->Expansion};
    Views.insert(std::move(V));
  }

  /// Records how the contributor sees the fields of the class of an object
  /// of type \p T, or of what a value of type \p T points to.
  void noteRecordViews(QualType T) {
    if (T.isNull() || T->isDependentType())
      return;
    T = T.getNonReferenceType();
    if (const auto *PT = T->getAs<PointerType>())
      T = PT->getPointeeType();
    while (const ArrayType *AT = Ctx.getAsArrayType(T))
      T = AT->getElementType();
    if (const RecordDecl *RD = T->getAsRecordDecl())
      noteRecordViews(RD);
  }

  /// Likewise for the class \p RD, and the classes it holds by value.
  void noteRecordViews(const RecordDecl *RD) {
    if (!(RD = RD->getDefinition()) || !RecordsViewed.insert(RD).second)
      return;
    for (const FieldDecl *F : RD->fields()) {
      noteView(F);
      if (!F->getType()->isReferenceType() && !F->getType()->isPointerType())
        noteRecordViews(F->getType());
    }
    if (const auto *CRD = dyn_cast<CXXRecordDecl>(RD))
      for (const CXXBaseSpecifier &B : CRD->bases())
        if (const RecordDecl *Base = B.getType()->getAsRecordDecl())
          noteRecordViews(Base);
  }

  /// Records \p D, a variable or a field the contributor defines that code
  /// outside the link unit may store to, if it is declared non-null at some
  /// level (UnsafetyScoreEntitySummary::OpenNonNull).
  void addOpenDeclaration(const NamedDecl *D) {
    if (Nullability.reachOf(D) != NullabilityModel::Reach::External ||
        Nullability.viewOf(D).find('!') == std::string::npos)
      return;
    if (std::optional<FileLocation> L = locate(D->getLocation()))
      OpenNonNull.insert({L->File, L->Line, L->Column, L->Expansion});
  }

  /// \returns whether code outside the link unit may use \p D, a global
  /// variable or a class, as it may call a function of FunctionVisibility::
  /// External: a variable it may refer to this very definition of, an
  /// inline variable or a class of a header that is visible.
  bool isOpen(const NamedDecl *D) const {
    bool InHeader = !SM.isInMainFile(SM.getExpansionLoc(D->getLocation())) &&
                    D->isExternallyVisible() &&
                    D->getVisibility() != HiddenVisibility &&
                    !D->getParentFunctionOrMethod();
    if (const auto *VD = dyn_cast<VarDecl>(D)) {
      switch (Ctx.GetGVALinkageForVariable(VD)) {
      case GVA_Internal:
      case GVA_AvailableExternally:
        return false;
      case GVA_DiscardableODR:
        return InHeader &&
               VD->getTemplateSpecializationKind() != TSK_ImplicitInstantiation;
      case GVA_StrongExternal:
      case GVA_StrongODR:
        return true;
      }
      llvm_unreachable("unknown GVALinkage");
    }
    const auto *RD = dyn_cast<CXXRecordDecl>(D);
    return InHeader && !(RD && RD->getTemplateSpecializationKind() ==
                                   TSK_ImplicitInstantiation);
  }

  /// Records in the definition of \p FD the parameters that the obligations
  /// from \p First on rely on (FunctionDefinition::TrustedParams).
  void addTrustedParams(const FunctionDecl &FD, size_t First) {
    std::vector<unsigned> &Trusted = Out.Definition->TrustedParams;
    for (size_t I = First; I < Out.Obligations.size(); ++I)
      if (Out.Obligations[I].By != Mechanism::None)
        for (EntityId Id : Out.Obligations[I].Assumes)
          if (auto It = OwnParams.find(Id); It != OwnParams.end())
            Trusted.push_back(It->second);
    llvm::sort(Trusted);
    Trusted.erase(llvm::unique(Trusted), Trusted.end());
  }

  /// Adds the Null obligation of storing \p Source where a value of type
  /// \p Target is expected, if the two disagree about which pointers below
  /// the outer one are declared non-null: one alias may then store null
  /// where the other trusts non-null. Nothing discharges it.
  void addAliasMismatch(const Expr *Source, QualType Target,
                        SourceLocation Loc) {
    if (!Source->isInstantiationDependent() &&
        Nullability.aliasMismatch(Source, Target))
      add(ObligationCategory::Null, Loc);
  }

  /// Adds the Null obligations of storing the value of \p Source where a
  /// value of type \p Target is expected (initializing, assigning, casting):
  /// of converting it if \p Required (the target is declared non-null), which
  /// the nullability-assign sanitizer traps if \p MayTrap (code generation
  /// checks this store), and of the alias it makes. \p Loc defaults to the
  /// location of \p Source.
  void addStoreConversions(const Expr *Source, QualType Target, bool Required,
                           bool MayTrap,
                           SourceLocation Loc = SourceLocation()) {
    if (Source->isInstantiationDependent() || Target.isNull() ||
        Target->isDependentType())
      return;
    // A scalar is initialized by the element of a braced list, or
    // value-initialized (null) by an empty one.
    if (const auto *ILE = dyn_cast<InitListExpr>(Source->IgnoreParens());
        ILE && ILE->getNumInits() == 1 && Target->isScalarType())
      Source = ILE->getInit(0);
    if (Loc.isInvalid())
      Loc = Source->getExprLoc();
    if (Required)
      addNullConversion(Source, Loc,
                        MayTrap && !isa<ImplicitValueInitExpr>(Source) &&
                            trappedBy(SanitizerKind::NullabilityAssign, Loc));
    addAliasMismatch(Source, Target, Loc);
  }

  /// Adds the Null obligations of initializing the variable \p VD: of
  /// converting its initializer, or, without one, of leaving the pointers
  /// declared non-null it holds zero (static storage) or indeterminate.
  void addVarInitializationConversions(const VarDecl *VD) {
    if (isa<ParmVarDecl, ImplicitParamDecl>(VD) || VD->isInvalidDecl() ||
        VD->getType()->isDependentType())
      return;
    const Expr *Init = VD->getInit();
    bool Defines =
        VD->isThisDeclarationADefinition() != VarDecl::DeclarationOnly;
    if (Defines)
      noteView(VD);
    if (!Init) {
      if (Defines && Nullability.holdsNonNull(VD->getType()))
        add(ObligationCategory::Null, VD->getLocation());
      return;
    }
    // Code generation checks the initialization of automatic variables
    // (not the binding of a reference, nor that of a __weak one, which ARC
    // initializes its own way); it emits that of the others as constants
    // where it can.
    QualType T = VD->getType();
    addStoreConversions(
        Init, T, NullabilityModel::isNonNullPointer(T.getNonReferenceType()),
        VD->hasLocalStorage() && !VD->isConstexpr() && !T->isReferenceType() &&
            T.getObjCLifetime() != Qualifiers::OCL_Weak);
  }

  /// Adds the Null obligations of passing the arguments of the call or
  /// construction \p Call: to the parameters declared non-null by a
  /// declaration of the callee (or by the type of the callee of an indirect
  /// call), and of the aliases they make. Objective-C message sends, whose
  /// methods do not trust their parameters (see NullabilityModel), are not
  /// charged.
  void addArgumentConversions(const Expr *Call) {
    if (Call->isInstantiationDependent())
      return;
    const FunctionDecl *Callee = nullptr;
    // Code generation checks the arguments of a call of a declared function,
    // and those of builtins its own way.
    bool MayTrap = true;
    if (const auto *CE = dyn_cast<CallExpr>(Call)) {
      Callee = CE->getDirectCallee();
      MayTrap = !CE->getBuiltinCallee();
      if (!Callee) {
        const FunctionProtoType *Proto = getCalleePrototype(CE);
        if (!Proto)
          return;
        for (auto [I, Arg] : llvm::enumerate(CE->arguments())) {
          if (I >= Proto->getNumParams())
            break;
          QualType T = Proto->getParamType(I);
          addStoreConversions(Arg, T, NullabilityModel::isNonNullPointer(T),
                              /*MayTrap=*/false);
        }
        return;
      }
    } else {
      const CXXConstructorDecl *Ctor =
          cast<CXXConstructExpr>(Call)->getConstructor();
      while (Ctor && Ctor->isInheritingConstructor()) {
        Ctor = Ctor->getInheritedConstructor().getConstructor();
        MayTrap = false;
      }
      Callee = Ctor;
    }
    if (!Callee)
      return;
    noteView(Callee);
    lifetimes::FunctionCallInfo Info(Call);
    for (auto [I, Arg] : llvm::enumerate(Info.Args)) {
      // A default argument is converted where it is written.
      if (isa<CXXDefaultArgExpr>(Arg))
        continue;
      const ParmVarDecl *Param = lifetimes::getParamForArg(*Callee, I);
      if (!Param)
        continue;
      SourceLocation Loc = Arg->getExprLoc();
      if (Nullability.requiresNonNullArgument(*Callee,
                                              Param->getFunctionScopeIndex()))
        addNullConversion(Arg, Loc,
                          MayTrap && trapsOnNullArgument(Callee, Param, Loc));
      addAliasMismatch(Arg, Param->getType(), Loc);
    }
  }

  /// Adds the Null obligation of the construction \p Construct by an implicit
  /// or defaulted default constructor that leaves a pointer declared non-null
  /// null or indeterminate.
  void addDefaultConstruction(const CXXConstructExpr *Construct) {
    const CXXConstructorDecl *Ctor = Construct->getConstructor();
    if (!Ctor || !Ctor->isDefaultConstructor() || Ctor->isUserProvided() ||
        Construct->isInstantiationDependent() ||
        !CheckedConstructions.insert(Construct).second)
      return;
    if (Nullability.defaultConstructionLeavesNull(Ctor->getParent()))
      add(ObligationCategory::Null, Construct->getExprLoc());
  }

  /// Adds the Null obligations of how the user-provided constructor \p Ctor
  /// initializes the pointers declared non-null among the members of its
  /// class (and of the anonymous structs and unions in it): those it
  /// converts, value-initializes (null) or leaves indeterminate without a
  /// default member initializer. Members of class type are charged where
  /// they are constructed, arrays where their braced list is.
  void addFieldInitializationConversions(const CXXConstructorDecl &Ctor) {
    if (Ctor.isDelegatingConstructor() || !Ctor.isUserProvided())
      return;
    addFieldInitializationConversions(Ctor, Ctor.getParent());
  }

  void addFieldInitializationConversions(const CXXConstructorDecl &Ctor,
                                         const RecordDecl *RD) {
    auto InitOf = [&](const FieldDecl *F) -> const CXXCtorInitializer * {
      const auto *It = llvm::find_if(Ctor.inits(), [&](const auto *Init) {
        return Init->getAnyMember() == F;
      });
      return It == Ctor.init_end() ? nullptr : *It;
    };
    for (const FieldDecl *F : RD->fields()) {
      if (F->isAnonymousStructOrUnion()) {
        const RecordDecl *Anon = F->getType()->getAsRecordDecl();
        if (!Anon)
          continue;
        if (!Anon->isUnion()) {
          addFieldInitializationConversions(Ctor, Anon);
          continue;
        }
        // One member of an anonymous union is initialized, if any.
        auto Member = llvm::find_if(Anon->fields(), [&](const FieldDecl *M) {
          return InitOf(M) || M->hasInClassInitializer();
        });
        if (Member != Anon->field_end())
          addFieldInitialization(Ctor, *Member, InitOf(*Member));
        else if (Nullability.holdsNonNull(F->getType()))
          add(ObligationCategory::Null, Ctor.getLocation());
        continue;
      }
      addFieldInitialization(Ctor, F, InitOf(F));
    }
  }

  /// Likewise for the field \p F, which \p Ctor initializes with \p Init
  /// if any.
  void addFieldInitialization(const CXXConstructorDecl &Ctor,
                              const FieldDecl *F,
                              const CXXCtorInitializer *Init) {
    QualType T = F->getType().getNonReferenceType();
    QualType Element = T;
    while (const ArrayType *AT = Ctx.getAsArrayType(Element))
      Element = AT->getElementType();
    if (!NullabilityModel::isNonNullPointer(Element))
      return;
    if (!Init) {
      if (!F->hasInClassInitializer())
        add(ObligationCategory::Null, Ctor.getLocation());
      return;
    }
    const Expr *E = Init->getInit();
    if (isa<CXXDefaultInitExpr>(E))
      return;
    if (isa<ImplicitValueInitExpr>(E))
      add(ObligationCategory::Null,
          Init->isWritten() ? Init->getSourceLocation() : Ctor.getLocation());
    else if (T == Element)
      // A constant evaluation of a constexpr constructor checks nothing; a
      // reference is bound unchecked.
      addStoreConversions(E, F->getType(), /*Required=*/true,
                          /*MayTrap=*/!Ctor.isConstexpr() &&
                              !F->getType()->isReferenceType());
  }

  /// Adds the Null obligations of the braced list \p ILE (in semantic form):
  /// of the elements it converts to members (or elements) declared non-null,
  /// and of those it value-initializes, unless done already.
  void addAggregateConversions(const InitListExpr *ILE) {
    if (ILE->isTransparent() || !AggregateInits.insert(ILE).second)
      return;
    addAggregateConversions(
        ILE->getType(), ILE->inits(),
        ILE->hasArrayFiller() ? ILE->getArrayFiller() : nullptr,
        ILE->getInitializedFieldInUnion(), ILE->getBeginLoc());
  }

  /// Likewise for the aggregate of type \p T initialized at \p Loc by
  /// \p Inits (bases first), and \p ArrayFiller for the elements of an array
  /// that have none; \p UnionField is the member of a union initialized.
  void addAggregateConversions(QualType T, llvm::ArrayRef<const Expr *> Inits,
                               const Expr *ArrayFiller,
                               const FieldDecl *UnionField,
                               SourceLocation Loc) {
    if (T->isDependentType())
      return;
    // The element \p Init of type \p Target.
    auto Element = [&](const Expr *Init, QualType Target) {
      if (!Init)
        return;
      if (const auto *Nested = dyn_cast<InitListExpr>(Init))
        addAggregateConversions(Nested);
      else if (isa<ImplicitValueInitExpr>(Init)) {
        if (Nullability.holdsNonNull(Target))
          add(ObligationCategory::Null, Loc);
      } else if (const auto *Construct = dyn_cast<CXXConstructExpr>(Init))
        addDefaultConstruction(Construct);
      else if (!isa<CXXDefaultInitExpr, CXXParenListInitExpr>(Init))
        addStoreConversions(
            Init, Target,
            NullabilityModel::isNonNullPointer(Target.getNonReferenceType()),
            /*MayTrap=*/false);
    };
    if (const ArrayType *AT = Ctx.getAsArrayType(T)) {
      for (const Expr *Init : Inits)
        Element(Init, AT->getElementType());
      Element(ArrayFiller, AT->getElementType());
      return;
    }
    const RecordDecl *RD = T->getAsRecordDecl();
    if (!RD)
      return;
    if (RD->isUnion()) {
      if (UnionField && !Inits.empty())
        Element(Inits.front(), UnionField->getType());
      return;
    }
    size_t I = 0;
    if (const auto *CRD = dyn_cast<CXXRecordDecl>(RD))
      for (const CXXBaseSpecifier &B : CRD->bases())
        Element(I < Inits.size() ? Inits[I++] : nullptr, B.getType());
    for (const FieldDecl *F : RD->fields()) {
      if (F->isUnnamedBitField())
        continue;
      if (I < Inits.size()) {
        Element(Inits[I++], F->getType());
      } else if (!F->hasInClassInitializer() &&
                 Nullability.holdsNonNull(F->getType())) {
        add(ObligationCategory::Null, Loc);
      }
    }
  }

  /// \returns whether returning null at \p Loc from \p FD stops the program:
  /// it is declared to return non-null, and the sanitizer checking that
  /// traps.
  ///
  /// A constant evaluation of a constexpr function checks nothing, and may
  /// initialize what is used at run time. The nullability-return check is
  /// only made when every parameter declared non-null by its type is
  /// non-null on entry: it relies on them being trusted, and on what
  /// that relies on, which is added to \p Assumes.
  bool returnTraps(const FunctionDecl &FD, SourceLocation Loc,
                   std::vector<EntityId> &Assumes) {
    if (!FD.getReturnType()->isPointerType() ||
        isa_and_nonnull<CoroutineBodyStmt>(FD.getBody()) || FD.isConstexpr())
      return false;
    // Code generation checks the attribute instead of the type when both
    // apply.
    if (FD.hasAttr<ReturnsNonNullAttr>() &&
        Traps.checksInContributor(SanitizerKind::ReturnsNonnullAttribute))
      return trappedBy(SanitizerKind::ReturnsNonnullAttribute, Loc);
    if (!NullabilityModel::isNonNullPointer(FD.getReturnType()) ||
        !trappedBy(SanitizerKind::NullabilityReturn, Loc))
      return false;
    for (const ParmVarDecl *P : FD.parameters()) {
      if (!NullabilityModel::isNonNullPointer(P->getType()))
        continue;
      NullabilityModel::Assumptions Decls;
      if (!Nullability.trustsParam(P, Decls) || !assumeAll(Decls, Assumes))
        return false;
    }
    return true;
  }

  /// Adds, once per contributor, the Null obligations of the parameters of
  /// \p Fn its body trusts to be non-null (or trusts what they point to to
  /// be), where its name escapes, at \p Loc (that of the contributor if
  /// invalid): the calls made through it are not seen, so converting their
  /// arguments is not charged.
  void addEscape(const FunctionDecl *Fn, SourceLocation Loc) {
    if (!EscapedFunctions.insert(Fn->getCanonicalDecl()).second)
      return;
    noteView(Fn);
    if (Loc.isInvalid() && Root)
      Loc = Root->getLocation();
    for (const ParmVarDecl *P : Fn->parameters())
      if (Nullability.trustsParam(P) || Nullability.nonNullBelow(P->getType()))
        add(ObligationCategory::Null, Loc);
  }

  /// \returns the value of the integer constant expression \p E, if it is one.
  std::optional<llvm::APSInt> constantValue(const Expr *E) const {
    Expr::EvalResult Result;
    if (E->isValueDependent() || !E->EvaluateAsInt(Result, Ctx))
      return std::nullopt;
    return Result.Val.getInt();
  }

  /// \returns the number of bits needed to represent every value the integer
  /// operand \p E may have as a signed integer, before it is promoted.
  unsigned signedWidth(const Expr *E) const {
    E = E->IgnoreParenImpCasts();
    QualType T = E->getType();
    if (!T->isIntegerType())
      return ~0u / 2;
    if (std::optional<llvm::APSInt> Value = constantValue(E))
      return Value->isSigned() ? Value->getSignificantBits()
                               : Value->getActiveBits() + 1;
    unsigned Width = Ctx.getIntWidth(T);
    if (const FieldDecl *BitField = E->getSourceBitField())
      Width = std::min(Width, BitField->getBitWidthValue());
    return T->isSignedIntegerOrEnumerationType() ? Width : Width + 1;
  }

  /// \returns whether the shift \p BO, computed in \p Computation, may shift
  /// by a negative amount or by at least the bit width, or, before C++20, may
  /// shift a signed value left into or past the sign bit.
  bool mayShiftBadly(const BinaryOperator *BO, QualType Computation) const {
    std::optional<llvm::APSInt> Amount = constantValue(BO->getRHS());
    if (!Amount || Amount->isNegative() ||
        Amount->getLimitedValue() >= Ctx.getIntWidth(Computation))
      return true;
    bool IsLeft = BO->getOpcode() == BO_Shl || BO->getOpcode() == BO_ShlAssign;
    return IsLeft && Computation->isSignedIntegerType() &&
           !Ctx.getLangOpts().CPlusPlus20;
  }

  /// \returns the type of \p E before it decays, if it is an array of known
  /// size.
  const ConstantArrayType *arrayTypeOf(const Expr *E) const {
    return Ctx.getAsConstantArrayType(E->IgnoreParenImpCasts()->getType());
  }

  /// \returns ConstantIndex if \p Base is an array of known size and
  /// \p Index (negated if \p Negate) is a constant that selects one of its
  /// elements. The bounds of the array are those of its type, which the cast
  /// and lifetime obligations of \p Base vouch for.
  Mechanism indexesWithinArray(const Expr *Base, const Expr *Index,
                               bool Negate) const {
    const ConstantArrayType *Array = arrayTypeOf(Base);
    std::optional<llvm::APSInt> Value = constantValue(Index);
    if (!Array || !Value)
      return Mechanism::None;
    // One more bit, so that it can be negated and compared as signed.
    llvm::APSInt Offset = Value->extend(Value->getBitWidth() + 1);
    Offset.setIsSigned(true);
    if (Negate)
      Offset = -Offset;
    llvm::APSInt Size(Array->getSize(), /*isUnsigned=*/true);
    return !Offset.isNegative() && llvm::APSInt::compareValues(Offset, Size) < 0
               ? Mechanism::ConstantIndex
               : Mechanism::None;
  }

  /// \returns the pointer that the arithmetic \p BO offsets, if it offsets
  /// one by an integer: `p + i`, `i + p`, `p - i`, but not `p - q`.
  static const Expr *offsetPointer(const BinaryOperator *BO) {
    const Expr *Ptr = BO->getLHS(), *Offset = BO->getRHS();
    if (!Ptr->getType()->isObjectPointerType())
      std::swap(Ptr, Offset);
    return Offset->getType()->isIntegerType() ? Ptr : nullptr;
  }

  /// \returns ConstantIndex if the pointer arithmetic \p BO offsets an array
  /// to one of its elements. The pointer one past the end is not accepted,
  /// since a dereference of it would not be charged a Bounds obligation.
  Mechanism arithmeticStaysInArray(const BinaryOperator *BO) const {
    const Expr *Ptr = offsetPointer(BO);
    if (!Ptr)
      return Mechanism::None;
    const Expr *Offset = Ptr == BO->getLHS() ? BO->getRHS() : BO->getLHS();
    return indexesWithinArray(Ptr, Offset,
                              /*Negate=*/BO->getOpcode() == BO_Sub ||
                                  BO->getOpcode() == BO_SubAssign);
  }

  /// Adds the obligations of \p E if it uses a standard library operation
  /// with preconditions.
  /// \returns whether it added a Bounds obligation.
  bool addLibraryPrecondition(const Expr *E, SourceLocation Loc) {
    bool AddedBounds = false;
    for (const LibraryPrecondition &Pre : getLibraryPrecondition(E)) {
      Mechanism By = Mechanism::None;
      if (Pre.Category == ObligationCategory::Bounds)
        By = stdArrayIndexWithinBounds(E);
      if (By == Mechanism::None && Pre.Checkable &&
          Library.stopsOnViolation(Pre.Callee))
        By = Mechanism::Hardening;
      if (Pre.Category != ObligationCategory::Bounds) {
        add(Pre.Category, Loc, By);
        continue;
      }
      addBounds(E, Loc, By);
      AddedBounds = true;
    }
    return AddedBounds;
  }

  /// Adds the Bounds obligation of \p E at \p Loc if the Safe Buffers model
  /// considers it unsafe and nothing else charges it, e.g. a call to
  /// `memcpy`. Raw pointer arithmetic and the standard library operations
  /// charged above are not charged again.
  /// \returns whether it added it.
  bool addSafeBuffersObligation(const Expr *E, SourceLocation Loc) {
    const SafeBuffersReport *R = SafeBuffers.lookup(E);
    return R && !R->Charged &&
           add(ObligationCategory::Bounds, Loc,
               R->Suppressed ? Mechanism::SafeBuffersOptOut : Mechanism::None);
  }

  /// \returns the ordinal of the obligation just added, if it charges the
  /// call of \p Callee for the contract of `[[clang::unsafe_buffer_usage]]`.
  std::optional<unsigned> contractOf(const FunctionDecl *Callee) const {
    if (!Callee || !Callee->hasAttr<UnsafeBufferUsageAttr>())
      return std::nullopt;
    return Out.Obligations.back().Ordinal;
  }

  /// Notes that the glvalue \p E is assigned: if it designates a union
  /// member (or a subobject of one, through `.` and array indexing), the
  /// assignment makes it the active member rather than reading it.
  void noteUnionWrite(const Expr *E) {
    while (true) {
      E = E->IgnoreParens();
      if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E);
          ICE && ICE->getCastKind() == CK_NoOp) {
        E = ICE->getSubExpr();
        continue;
      }
      if (const auto *ME = dyn_cast<MemberExpr>(E)) {
        UnionWrites.insert(ME);
        if (ME->isArrow())
          return;
        E = ME->getBase();
        continue;
      }
      if (const auto *BO = dyn_cast<BinaryOperator>(E);
          BO && BO->isPtrMemOp()) {
        UnionWrites.insert(BO);
        if (BO->getOpcode() == BO_PtrMemI)
          return;
        E = BO->getLHS();
        continue;
      }
      if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E);
          ASE && isArray(ASE->getBase())) {
        E = ASE->getBase()->IgnoreParenImpCasts();
        continue;
      }
      return;
    }
  }

  /// Notes that an object is constructed at the address \p Address: if it is
  /// `&m` for a union member m, it makes m the active member.
  void noteUnionConstruction(const Expr *Address) {
    Address = Address->IgnoreParenImpCasts();
    if (const auto *UO = dyn_cast<UnaryOperator>(Address);
        UO && UO->getOpcode() == UO_AddrOf)
      noteUnionWrite(UO->getSubExpr());
  }

  /// Adds the Union obligation of \p E if it names a member of a union and
  /// is not assigned (which makes it the active member).
  void addUnionRead(const MemberExpr *E) {
    const auto *Field = dyn_cast<FieldDecl>(E->getMemberDecl());
    if (Field && Field->getParent()->isUnion())
      addUnionRead(E, E->getMemberLoc());
  }

  /// Adds the Union obligation of \p E, which reads a member of a union (a
  /// member access, or `.*` or `->*`) at \p Loc, unless it is assigned.
  /// Taking its address or binding a reference to it counts as reading it:
  /// what is done with the address is not followed. In C, where reading
  /// another member than the last one stored reinterprets its bytes (C11
  /// 6.5.2.3p3), only a member that may have a trap representation counts.
  void addUnionRead(const Expr *E, SourceLocation Loc) {
    if (UnionWrites.contains(E))
      return;
    if (!Ctx.getLangOpts().CPlusPlus &&
        !mayHaveTrapRepresentation(E->getType(), Ctx, /*Enums=*/false))
      return;
    if (add(ObligationCategory::Union, Loc))
      UnionObligations.push_back({E, Out.Obligations.size() - 1});
  }

  /// Adds the Bounds obligation of the operation \p S, decided by \p By. If
  /// nothing decides it, it is suppressed when the developer suppressed the
  /// -Wunsafe-buffer-usage warning about \p S. If nothing decides it, it
  /// may be exported if \p Buffer depends on what the callers provide.
  void addBounds(const Stmt *S, SourceLocation Loc,
                 Mechanism By = Mechanism::None, const Expr *Buffer = nullptr) {
    if (By == Mechanism::None) {
      const SafeBuffersReport *R = SafeBuffers.lookup(S);
      if (R && R->Suppressed)
        By = Mechanism::SafeBuffersOptOut;
    }
    if (add(ObligationCategory::Bounds, Loc, By) && Buffer)
      BoundsObligations.push_back({Buffer, Out.Obligations.size() - 1});
  }

  /// Exports the caller-only obligations (see isCallerOnly) of \p FD, from
  /// the one at \p First on, that nothing decides and whose operand depends
  /// on what the callers provide, per \p Origins, or, if \p FD is annotated
  /// `[[clang::unsafe_buffer_usage]]`, its Bounds obligations. Null
  /// obligations, and the other obligations the function can check itself,
  /// stay in the body.
  void exportObligations(const FunctionDecl &FD,
                         const ParameterOrigins &Origins, size_t First) {
    // The parameters whose object an operation in the function may end. The
    // lifetime of what the caller passes is then not what the caller knows
    // about it. This is flow-insensitive: a dereference before the
    // operation counts too.
    std::optional<llvm::SmallBitVector> MayEnd;
    auto MayBeEnded = [&](unsigned Param) {
      if (!MayEnd) {
        MayEnd.emplace(FD.getNumParams());
        for (const ObjectEnding &E : findEndings(FD)) {
          // An object other than a pointer (a view, or one holding
          // pointers) may also end what its value depends on.
          ParameterOrigin O = Origins.trace(E.Object);
          if (!E.Object->getType()->isPointerType())
            O.join(Origins.traceObject(E.Object));
          if (O.dependsOnCaller())
            for (unsigned I : O.Params.set_bits())
              if (I < MayEnd->size())
                MayEnd->set(I);
        }
      }
      return MayEnd->test(Param);
    };
    // A coroutine may use its parameters after it first suspends, when the
    // caller's objects may have ended.
    bool Coroutine = isa_and_nonnull<CoroutineBodyStmt>(FD.getBody());
    auto Export = [&](size_t Index, const ParameterOrigin &Origin) {
      Obligation &O = Out.Obligations[Index];
      assert(isCallerOnly(O.Category) && "exporting what the callee checks");
      if (O.By != Mechanism::None || !O.Conditional.empty() ||
          !Origin.dependsOnCaller())
        return;
      // Only the parameters that may carry what the obligation is about.
      ParameterOrigin From = Origin;
      for (unsigned I : Origin.Params.set_bits())
        if (!mayExportFor(FD, I, O.Category))
          From.Params.reset(I);
      if (From.Params.none() && !From.Closure)
        return;
      O.By = Mechanism::Exported;
      O.Param = getParam(From, FD);
      // What a call knows about its argument is about an address: a value
      // passed by value (an integer, a union) is Opaque.
      O.Export = From.K == ParameterOrigin::Exact && O.Param &&
                         (*O.Param == ImplicitObjectParam ||
                          passesAddress(FD.getParamDecl(*O.Param)->getType()))
                     ? ExportKind::Argument
                     : ExportKind::Opaque;
      if (O.Category == ObligationCategory::Lifetime &&
          O.Export == ExportKind::Argument &&
          (Coroutine || MayBeEnded(*O.Param)))
        O.Export = ExportKind::Opaque;
      // A call forwarding none of the parameters (or captures) it depends on
      // decides it: its caller provides none of them.
      if (!O.Param) {
        for (unsigned I : From.Params.set_bits())
          O.Params.push_back(I == FD.getNumParams() ? ImplicitObjectParam : I);
        if (From.Closure && !llvm::is_contained(O.Params, ImplicitObjectParam))
          O.Params.push_back(ImplicitObjectParam);
      }
    };
    for (auto [Site, Pointer, Index] : LifetimeObligations)
      Export(Index, Origins.trace(Pointer));
    for (auto [Cast, Index] : CastObligations)
      Export(Index, traceCastOperand(Cast, Origins));
    for (auto [Member, Index] : UnionObligations)
      Export(Index, traceUnionObject(Member, FD, Origins));
    if (!FD.hasAttr<UnsafeBufferUsageAttr>()) {
      // The extent of an array is that of its type, whatever the caller
      // passes.
      for (auto [Buffer, Index] : BoundsObligations)
        if (!isArray(Buffer))
          Export(Index, Origins.trace(Buffer));
      return;
    }
    for (size_t I = First; I < Out.Obligations.size(); ++I) {
      Obligation &O = Out.Obligations[I];
      if (O.Category == ObligationCategory::Bounds && O.By == Mechanism::None &&
          O.Conditional.empty()) {
        O.By = Mechanism::Exported;
        O.Export = ExportKind::Contract;
      }
    }
  }

  /// \returns whether obligations of category \p C (any category, if none)
  /// that depend on the origin \p I of \p FD (a parameter, or `this`
  /// numbered after them; see ParameterOrigin) may be exported for it.
  bool mayExportFor(const FunctionDecl &FD, unsigned I,
                    std::optional<ObligationCategory> C) const {
    if (I == FD.getNumParams())
      return exportsForObject(&FD) && (!C || isExportedForObject(*C));
    return I < FD.getNumParams() &&
           mayCarry(FD.getParamDecl(I)->getType(), Ctx);
  }

  /// \returns the parameter of \p FD that \p O depends on, if one, with
  /// `this` as ImplicitObjectParam.
  static std::optional<unsigned> getParam(const ParameterOrigin &O,
                                          const FunctionDecl &FD) {
    std::optional<unsigned> Param = O.getParam();
    if (Param && *Param == FD.getNumParams())
      return ImplicitObjectParam;
    return Param;
  }

  /// \returns the origin of what the unchecked cast \p CE converts: the
  /// value of its operand (an integer parameter converted to a pointer is
  /// Derived from it), or, for a cast to a reference type, the object it
  /// designates (reinterpreting the function's own copy of a parameter is
  /// not up to the caller).
  static ParameterOrigin traceCastOperand(const CastExpr *CE,
                                          const ParameterOrigins &Origins) {
    const auto *Explicit = dyn_cast<ExplicitCastExpr>(CE);
    const Expr *Operand =
        Explicit ? Explicit->getSubExprAsWritten() : CE->getSubExpr();
    return CE->isGLValue() ? Origins.traceObject(Operand)
                           : Origins.trace(Operand);
  }

  /// \returns the origin of the union whose member \p E (a member access, or
  /// `.*` or `->*`) reads: the pointer it is reached through, if any, or the
  /// parameter of \p FD it is (part of) if it is passed by value, whose
  /// active member the caller chose. A reference parameter is traced exactly
  /// (it is never rebound), so a read through it is an Argument export, as
  /// one through a pointer.
  static ParameterOrigin traceUnionObject(const Expr *E, const FunctionDecl &FD,
                                          const ParameterOrigins &Origins) {
    const Expr *Base;
    bool IsArrow;
    if (const auto *ME = dyn_cast<MemberExpr>(E)) {
      Base = ME->getBase();
      IsArrow = ME->isArrow();
    } else {
      const auto *BO = cast<BinaryOperator>(E);
      Base = BO->getLHS();
      IsArrow = BO->getOpcode() == BO_PtrMemI;
    }
    if (IsArrow)
      return Origins.trace(Base);
    const Expr *Root = Base;
    while (true) {
      Root = Root->IgnoreParenImpCasts();
      if (const auto *ME = dyn_cast<MemberExpr>(Root); ME && !ME->isArrow()) {
        Root = ME->getBase();
        continue;
      }
      if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(Root);
          ASE && isArray(ASE->getBase())) {
        Root = ASE->getBase();
        continue;
      }
      break;
    }
    if (const auto *DRE = dyn_cast<DeclRefExpr>(Root))
      if (const auto *P = dyn_cast<ParmVarDecl>(DRE->getDecl());
          P && !P->getType()->isReferenceType() &&
          P->getDeclContext() == static_cast<const DeclContext *>(&FD)) {
        ParameterOrigin O = ParameterOrigin::exact(P->getFunctionScopeIndex(),
                                                   FD.getNumParams());
        O.downgrade();
        return O;
      }
    return Origins.traceObject(Base);
  }

  /// Notes that the function \p E names, if any, may be called where no
  /// call shows it, unless \p E is the callee of a call.
  void noteFunctionReference(const Expr *E) {
    if (const FunctionDecl *Fn = getNamedFunction(E);
        Fn && !CalleeReferences.contains(E))
      addAddressTaken(Fn, E->getExprLoc());
  }

  static bool isDefinition(const NamedDecl *D) {
    if (const auto *FD = dyn_cast<FunctionDecl>(D))
      return FD->doesThisDeclarationHaveABody();
    if (const auto *VD = dyn_cast<VarDecl>(D))
      return VD->isThisDeclarationADefinition() != VarDecl::DeclarationOnly;
    if (const auto *TD = dyn_cast<TagDecl>(D))
      return TD->isThisDeclarationADefinition();
    return false;
  }

  /// Records the definition of the function \p FD, if it has a location,
  /// and that its callers are not all known when it is `main` or a
  /// constructor or destructor function, which the program's startup and
  /// exit call, or overrides a method of a system header, which system code
  /// may call.
  void addDefinition(const FunctionDecl *FD) {
    const auto *MD = dyn_cast<CXXMethodDecl>(FD);
    // The runtime calls `main` and the functions it runs before or after it
    // with arguments; it converts none of those of `main` to what they are
    // declared, as if `main` escaped.
    if (FD->isMain() || FD->hasAttr<ConstructorAttr>() ||
        FD->hasAttr<DestructorAttr>() || (MD && overridesSystemMethod(MD)))
      addAddressTaken(FD, SourceLocation(), /*Escapes=*/FD->isMain());
    std::optional<FileLocation> L = locate(FD->getLocation());
    if (!L)
      return;
    FunctionDefinition Def;
    Def.File = L->File;
    Def.Line = L->Line;
    Def.Column = L->Column;
    Def.Expansion = L->Expansion;
    Out.NameFile = L->File;
    switch (Ctx.GetGVALinkageForFunction(FD)) {
    case GVA_Internal:
      Def.Vis = FunctionVisibility::Internal;
      break;
    case GVA_AvailableExternally:
      Def.Vis = FunctionVisibility::Discardable;
      break;
    case GVA_DiscardableODR:
      // An inline function of a header may be called by code that includes
      // the header outside the link unit, unless it is hidden (or local to a
      // function). An implicit instantiation is that code's own: one API
      // copy for each instantiation would make the cost of a template that
      // of how often the link unit instantiates it.
      Def.Vis = !SM.isInMainFile(SM.getExpansionLoc(FD->getLocation())) &&
                        FD->isExternallyVisible() &&
                        FD->getVisibility() != HiddenVisibility &&
                        !FD->getParentFunctionOrMethod() &&
                        FD->getTemplateSpecializationKind() !=
                            TSK_ImplicitInstantiation
                    ? FunctionVisibility::External
                    : FunctionVisibility::Discardable;
      break;
    case GVA_StrongExternal:
    case GVA_StrongODR:
      Def.Vis = FunctionVisibility::External;
      break;
    }
    Def.Virtual = MD && MD->isVirtual();
    Out.Definition = Def;
  }

  /// \returns whether \p MD overrides, directly or not, a method declared in
  /// a system header.
  bool overridesSystemMethod(const CXXMethodDecl *MD) const {
    llvm::SmallVector<const CXXMethodDecl *, 4> Worklist{MD};
    llvm::SmallPtrSet<const CXXMethodDecl *, 4> Visited{MD};
    while (!Worklist.empty())
      for (const CXXMethodDecl *Overridden :
           Worklist.pop_back_val()->overridden_methods()) {
        if (System.isSystem(Overridden))
          return true;
        if (Visited.insert(Overridden).second)
          Worklist.push_back(Overridden);
      }
    return false;
  }

  /// Notes that \p Fn may be called where no call shows it, from where its
  /// name escapes at \p Loc (see addEscape) if \p Escapes. A function the
  /// runtime calls (`main`), or system code calls as the override of its
  /// method, does not trust more than what that code passes.
  void addAddressTaken(const FunctionDecl *Fn,
                       SourceLocation Loc = SourceLocation(),
                       bool Escapes = true) {
    if (Escapes)
      addEscape(Fn, Loc);
    if (!mayExport(Fn))
      return;
    if (std::optional<EntityId> Id = AddEntity(Fn))
      AddressTaken.insert(*Id);
  }

  /// Notes that the call operators of \p RD may be called where no call
  /// shows it, from \p Loc.
  void addCallOperators(const CXXRecordDecl *RD, SourceLocation Loc) {
    if (!RD)
      return;
    for (const Decl *D : RD->decls()) {
      if (const auto *MD = dyn_cast<CXXMethodDecl>(D);
          MD && MD->getOverloadedOperator() == OO_Call && !MD->isTemplated())
        addAddressTaken(MD, Loc);
      if (const auto *FTD = dyn_cast<FunctionTemplateDecl>(D);
          FTD && FTD->getTemplatedDecl()->getOverloadedOperator() == OO_Call)
        for (const FunctionDecl *Spec : FTD->specializations())
          addAddressTaken(Spec, Loc);
    }
  }

  /// Notes what the call of \p Callee, a function of a system header, with
  /// \p Args may call outside system headers: the call operators of the
  /// objects it is given (a comparator, a functor stored in a
  /// `std::function`), and what its code calls, at \p Loc.
  void addSystemCall(const FunctionDecl *Callee,
                     llvm::ArrayRef<const Expr *> Args,
                     SourceLocation Loc = SourceLocation()) {
    for (const Expr *Arg : Args) {
      const CXXRecordDecl *RD =
          Arg->getType().getNonReferenceType()->getAsCXXRecordDecl();
      if (RD && !RD->isLambda() && !System.isSystem(RD))
        addCallOperators(RD, Loc);
    }
    for (const FunctionDecl *Fn : System.reach(Callee))
      addAddressTaken(Fn, Loc);
  }

  /// Notes that \p Callee is called where no call is recorded: by implicit
  /// code, or as an implicit function (a defaulted assignment, say), which
  /// has no summary, in which case it is what it calls.
  void addImplicitCall(const FunctionDecl *Callee) {
    if (System.isSystem(Callee) || Callee->isImplicit())
      addSystemCall(Callee, {});
    else
      addAddressTaken(Callee);
  }

  /// Notes the calls in \p S, implicit code that is not traversed (the calls
  /// of `begin`, `end` and the iterator a range-based for makes, say), but
  /// not those in \p Skip, which is.
  void addImplicitCalls(const Stmt *S, const Stmt *Skip = nullptr) {
    llvm::SmallVector<const Stmt *, 8> Worklist{S};
    while (!Worklist.empty()) {
      S = Worklist.pop_back_val();
      if (!S || S == Skip || isa<LambdaExpr>(S))
        continue;
      if (const auto *Call = dyn_cast<CallExpr>(S)) {
        if (const FunctionDecl *Callee = Call->getDirectCallee())
          addImplicitCall(Callee);
      } else if (const auto *Construct = dyn_cast<CXXConstructExpr>(S)) {
        addImplicitCall(Construct->getConstructor());
      }
      llvm::append_range(Worklist, S->children());
    }
  }

  /// Notes the functions named in \p S, which is not traversed.
  bool findFunctionReferences(const Stmt *S) {
    if (S)
      FunctionReferenceFinder([this](const FunctionDecl *Fn) {
        addAddressTaken(Fn);
      }).TraverseStmt(S);
    return true;
  }

  /// \returns whether passing null at \p Loc to the parameter \p Param of
  /// \p Callee stops the program: it is declared non-null, and the sanitizer
  /// that code generation emits for it traps (see EmitNonNullArgCheck).
  bool trapsOnNullArgument(const FunctionDecl *Callee, const ParmVarDecl *Param,
                           SourceLocation Loc) const {
    if (!Callee || !Param || !Param->getType()->isPointerType())
      return false;
    bool NonNullAttribute = NullabilityModel::hasNonNullAttribute(
        *Callee, Param->getFunctionScopeIndex());
    // The attribute is checked instead of the type when both apply.
    if (NonNullAttribute &&
        Traps.checksInContributor(SanitizerKind::NonnullAttribute))
      return trappedBy(SanitizerKind::NonnullAttribute, Loc);
    return Param->getTypeSourceInfo() &&
           Param->getType()->getNullability() == NullabilityKind::NonNull &&
           trappedBy(SanitizerKind::NullabilityArg, Loc);
  }

  /// \returns the arguments of \p Call matched with the parameters of
  /// \p Signature they initialize. The implicit object argument and variadic
  /// arguments initialize none.
  llvm::SmallVector<PendingArgument, 4>
  getArguments(const Expr *Call, const FunctionDecl &Signature) const {
    llvm::SmallVector<PendingArgument, 4> Args;
    lifetimes::FunctionCallInfo Info(Call);
    for (auto [I, Arg] : llvm::enumerate(Info.Args))
      if (const ParmVarDecl *Param = lifetimes::getParamForArg(Signature, I))
        Args.push_back(
            {Arg, Param->getFunctionScopeIndex(), Param->getType(),
             trapsOnNullArgument(&Signature, Param, Arg->getExprLoc())});
    return Args;
  }

  /// Records the call \p Call at \p Loc, whose contract obligation has the
  /// ordinal \p Contract. Objective-C message sends are not calls recorded.
  void addCall(const CallExpr *Call, SourceLocation Loc,
               std::optional<unsigned> Contract) {
    if (Call->getBuiltinCallee() ||
        isa<CXXPseudoDestructorExpr>(Call->getCallee()->IgnoreParens()))
      return;
    const FunctionDecl *Callee = Call->getDirectCallee();
    PendingCall Pending;
    Pending.Call = Call;
    // The function whose parameters the arguments initialize.
    const FunctionDecl *Signature = Callee;
    CallKind Kind;
    if (!Callee) {
      Kind = CallKind::Indirect;
    } else if (isTypeErasedCall(Callee)) {
      Kind = CallKind::Indirect;
      Callee = nullptr;
    } else {
      if (System.isSystem(Callee)) {
        addSystemCall(Callee,
                      llvm::ArrayRef(Call->getArgs(), Call->getNumArgs()), Loc);
        return;
      }
      // Functions without code of their own are not summarized: what they
      // call is called where no call shows it.
      if (Callee->isImplicit()) {
        addImplicitCall(Callee);
        return;
      }
      Kind = isa<CXXOperatorCallExpr>(Call) ? CallKind::Operator
                                            : CallKind::Direct;
      if (const auto *MD = dyn_cast<CXXMethodDecl>(Callee);
          MD && MD->isVirtual())
        Callee = resolveVirtual(Call, MD, Kind);
      // A call of a function that exports nothing does not matter.
      if (Kind != CallKind::Virtual && !Contract && !mayExport(Callee))
        return;
    }

    if (Signature) {
      Pending.Args = getArguments(Call, *Signature);
      if (lifetimes::FunctionCallInfo Info(Call);
          exportsForObject(Signature) &&
          lifetimes::hasImplicitObjectArg(*Signature) && !Info.Args.empty())
        Pending.Object = Info.Args.front();
    } else {
      const FunctionProtoType *Proto = getCalleePrototype(Call);
      for (auto [I, Arg] : llvm::enumerate(Call->arguments()))
        Pending.Args.push_back({Arg, static_cast<unsigned>(I),
                                Proto && I < Proto->getNumParams()
                                    ? Proto->getParamType(I)
                                    : Arg->getType(),
                                false});
    }
    addCallSite(Kind, Callee, Loc, Contract, std::move(Pending));
  }

  /// \returns the method a call of the virtual \p MD reaches, and sets
  /// \p Kind to Virtual if it may reach its overriders.
  const FunctionDecl *resolveVirtual(const CallExpr *Call,
                                     const CXXMethodDecl *MD, CallKind &Kind) {
    const Expr *Base = nullptr;
    if (const auto *MCE = dyn_cast<CXXMemberCallExpr>(Call)) {
      const auto *ME = dyn_cast<MemberExpr>(MCE->getCallee()->IgnoreParens());
      if (!ME)
        return MD;
      if (ME->hasQualifier())
        return MD;
      Base = ME->getBase();
    } else if (isa<CXXOperatorCallExpr>(Call) && Call->getNumArgs()) {
      Base = Call->getArg(0);
    }
    if (Base)
      if (const CXXMethodDecl *Target =
              MD->getDevirtualizedMethod(Base, Ctx.getLangOpts().AppleKext))
        return Target;
    Kind = CallKind::Virtual;
    return MD;
  }

  /// Records the construction \p Construct, whose contract obligation has the
  /// ordinal \p Contract.
  void addConstruction(const CXXConstructExpr *Construct,
                       std::optional<unsigned> Contract) {
    const CXXConstructorDecl *Ctor = Construct->getConstructor();
    // An inheriting constructor passes its arguments on to the one it
    // inherits, which may be of a system header, or implicit.
    while (Ctor && Ctor->isInheritingConstructor())
      Ctor = Ctor->getInheritedConstructor().getConstructor();
    if (!Ctor)
      return;
    if (System.isSystem(Ctor)) {
      addSystemCall(
          Ctor, llvm::ArrayRef(Construct->getArgs(), Construct->getNumArgs()),
          Construct->getExprLoc());
      return;
    }
    if (Ctor->isImplicit()) {
      // An implicit constructor has no summary: its calls are made here.
      if (!Ctor->isTrivial())
        addImplicitConstructorCalls(Ctor, Construct->getExprLoc(), 0);
      return;
    }
    if (Ctor->isTrivial() || (!Contract && !mayExport(Ctor)))
      return;
    PendingCall Pending;
    Pending.Call = Construct;
    Pending.Args = getArguments(Construct, *Ctor);
    Pending.ConstructsThis = ThisConstructions.contains(Construct);
    addCallSite(CallKind::Constructor, Ctor, Construct->getExprLoc(), Contract,
                std::move(Pending));
  }

  /// Records at \p Loc the constructions the initializers of the implicit
  /// constructor \p Ctor make, but not those of default member initializers,
  /// which are the class's. What they are given is not known here.
  void addImplicitConstructorCalls(const CXXConstructorDecl *Ctor,
                                   SourceLocation Loc, unsigned Depth) {
    if (Depth > 8)
      return;
    for (const CXXCtorInitializer *Init : Ctor->inits()) {
      llvm::SmallVector<const Stmt *, 4> Worklist{Init->getInit()};
      while (!Worklist.empty()) {
        const Stmt *S = Worklist.pop_back_val();
        if (!S || isa<CXXDefaultInitExpr, LambdaExpr>(S))
          continue;
        if (const auto *Construct = dyn_cast<CXXConstructExpr>(S)) {
          const CXXConstructorDecl *Inner = Construct->getConstructor();
          if (Inner && System.isSystem(Inner)) {
            addSystemCall(Inner, {}, Loc);
          } else if (Inner && Inner->isImplicit()) {
            if (!Inner->isTrivial())
              addImplicitConstructorCalls(Inner, Loc, Depth + 1);
          } else if (Inner && mayExport(Inner)) {
            PendingCall Pending;
            Pending.Call = Construct;
            addCallSite(CallKind::Constructor, Inner, Loc, std::nullopt,
                        std::move(Pending));
          }
        }
        llvm::append_range(Worklist, S->children());
      }
    }
  }

  void addCallSite(CallKind Kind, const FunctionDecl *Callee,
                   SourceLocation Loc, std::optional<unsigned> Contract,
                   PendingCall Pending) {
    std::optional<EntityId> Id;
    if (Callee && !(Id = AddEntity(Callee)))
      return;
    std::optional<FileLocation> L = locate(Loc);
    if (!L)
      return;
    CallSite Site{Kind, Id, L->File, L->Line, L->Column};
    Site.Expansion = L->Expansion;
    Site.Ordinal = CallOrdinals[{L->File, L->Line, L->Column, L->Expansion}]++;
    Site.ContractOrdinal = Contract;
    Pending.Index = Out.Calls.size();
    Pending.FullExpression = FullExpression;
    Pending.EmittedElsewhere = EmittedElsewhere;
    Out.Calls.push_back(std::move(Site));
    PendingCalls.push_back(std::move(Pending));
  }

  /// Records what the calls of the contributor, in the body of \p FD if it
  /// is a function, know about their arguments, where they are made.
  void finishCalls(const FunctionDecl *FD, const NonNullResults &NonNull,
                   const LifetimeProofs *Proven,
                   const ParameterOrigins &Origins) {
    // The parameter of FD (ImplicitObjectParam for `this`) whose exports an
    // argument with the origin From forwards, if any.
    auto Forwarded = [&](const ParameterOrigin &From) {
      std::optional<unsigned> Param;
      if (FD && From.K == ParameterOrigin::Exact &&
          mayExportFor(*FD, *From.getParam(), std::nullopt))
        Param = getParam(From, *FD);
      return Param;
    };
    for (const PendingCall &Call : PendingCalls) {
      CallSite &Site = Out.Calls[Call.Index];
      bool Indirect = Site.Kind == CallKind::Indirect;
      for (const PendingArgument &Arg : Call.Args) {
        CallArgument A{Arg.Param};
        bool IsReference = Arg.ParamType->isReferenceType();
        if (isPointerLike(Arg.ParamType)) {
          if (NonNull.Values.contains(getArgumentValue(Arg.Arg)))
            A.Null = Mechanism::KnownNonNull;
          else if (Arg.TrapsOnNull)
            A.Null = Mechanism::Sanitizer;
          if (Proven && Proven->Arguments.contains(Arg.Arg))
            A.Lifetime = Mechanism::LifetimeSafety;
          else if (FD && !Call.EmittedElsewhere &&
                   Arg.ParamType->isObjectPointerType())
            SaferCpp.decideArgument(*FD, Call.Call, Arg.Arg, Arg.ParamType,
                                    Call.FullExpression, A);
        }
        if (!Indirect && mayCarry(Arg.ParamType, Ctx))
          A.Forwards = Forwarded(traceArgument(Arg, Origins));
        if (Indirect) {
          llvm::SmallPtrSet<const RecordDecl *, 4> Visiting;
          unsigned Levels = getIndirectionLevels(Arg.ParamType, Ctx, Visiting);
          bool OuterValid = (IsReference || A.Null != Mechanism::None) &&
                            A.Lifetime != Mechanism::None;
          A.Unprotected = Levels && OuterValid ? Levels - 1 : Levels;
        }
        if (A.Null != Mechanism::None || A.Lifetime != Mechanism::None ||
            !A.Conditional.empty() || A.Forwards || A.Unprotected)
          Site.Arguments.push_back(std::move(A));
      }
      // The object a method is called on, or a constructor constructs, is
      // only recorded when it is the caller's own (or the object a pointer
      // parameter points to, a reference parameter designates).
      std::optional<unsigned> Object;
      if (Call.ConstructsThis && FD && exportsForObject(FD))
        Object = ImplicitObjectParam;
      else if (Call.Object && !Indirect)
        Object = Forwarded(Call.Object->getType()->isPointerType()
                               ? Origins.trace(Call.Object)
                               : Origins.traceObject(Call.Object));
      if (Object) {
        CallArgument A{ImplicitObjectParam};
        A.Forwards = Object;
        Site.Arguments.push_back(std::move(A));
      }
    }
  }

  /// \returns the origin of what the argument \p Arg passes: the pointer
  /// (or the pointer a reference to one designates), the object a reference
  /// designates, or the value of anything else, an object of class type
  /// passed by value being a copy of the one its constructor copies.
  static ParameterOrigin traceArgument(const PendingArgument &Arg,
                                       const ParameterOrigins &Origins) {
    if (isPointerLike(Arg.ParamType))
      return Origins.trace(Arg.Arg);
    if (Arg.ParamType->isReferenceType())
      return Origins.traceObject(Arg.Arg);
    const Expr *Value = Arg.Arg->IgnoreImplicit();
    if (const auto *Copy = dyn_cast<CXXConstructExpr>(Value);
        Copy && Copy->getConstructor()->isCopyOrMoveConstructor())
      Value = Copy->getArg(0);
    return Origins.trace(Value);
  }

  /// \returns ConstantIndex if \p E indexes a `std::array` by a constant
  /// that selects one of its elements.
  Mechanism stdArrayIndexWithinBounds(const Expr *E) const {
    const auto *Op = dyn_cast<CXXOperatorCallExpr>(E);
    if (!Op || Op->getOperator() != OO_Subscript || Op->getNumArgs() != 2)
      return Mechanism::None;
    const auto *Spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(
        Op->getArg(0)->getType()->getAsCXXRecordDecl());
    if (!Spec || getStdClassName(Spec) != "array" ||
        Spec->getTemplateArgs().size() != 2 ||
        Spec->getTemplateArgs()[1].getKind() != TemplateArgument::Integral)
      return Mechanism::None;
    std::optional<llvm::APSInt> Index = constantValue(Op->getArg(1));
    llvm::APSInt Size = Spec->getTemplateArgs()[1].getAsIntegral();
    return Index && !Index->isNegative() &&
                   llvm::APSInt::compareValues(*Index, Size) < 0
               ? Mechanism::ConstantIndex
               : Mechanism::None;
  }

  /// Adds the obligations of \p Site dereferencing \p Pointer. \p Trapped
  /// is whether the null sanitizer stops the program if it is null. A pointer
  /// declared non-null has no Null obligation here: it was charged where it
  /// became non-null.
  void addDereference(const Expr *Site, const Expr *Pointer, SourceLocation Loc,
                      bool Trapped) {
    if (NotAccessed.contains(Site))
      return;
    // A pointer declared non-null by declarations other translation units
    // see is decided by that, if they agree.
    std::vector<EntityId> Assumes;
    bool Declared = declaredNonNull(Pointer, Assumes);
    bool Owned = !isa<ArraySubscriptExpr>(Site) && isOwnedPointer(Pointer);
    if (!(Declared && Assumes.empty()) &&
        add(ObligationCategory::Null, Loc,
            Trapped    ? Mechanism::Sanitizer
            : Declared ? Mechanism::DeclaredNonNull
            : Owned    ? Mechanism::OwnerInvariant
                       : Mechanism::None)) {
      if (Declared && !Trapped)
        Out.Obligations.back().Assumes = sortUnique(std::move(Assumes));
      else if (Owned && !Trapped)
        Out.Obligations.back().Trusts = OwnerId;
      NullObligations.push_back({Site, Pointer, Out.Obligations.size() - 1});
    }
    if (add(ObligationCategory::Lifetime, Loc,
            Owned ? Mechanism::OwnerInvariant : Mechanism::None)) {
      if (Owned)
        Out.Obligations.back().Trusts = OwnerId;
      // Blocks are analyzed on their own, so the analysis of the contributor
      // does not prove what they dereference.
      if (!EmittedElsewhere) {
        FullExpressionOf[Site] = FullExpression;
        LifetimeObligations.push_back(
            {Site, Pointer, Out.Obligations.size() - 1});
      }
    }
  }

  /// \returns whether \p Pointer is the value of a pointer field that the
  /// owner class whose member function is collected declares, of the object
  /// it is called on (see Mechanism::OwnerInvariant). Code emitted elsewhere
  /// (blocks) may run once the object is gone.
  bool isOwnedPointer(const Expr *Pointer) const {
    if (!Owner || EmittedElsewhere)
      return false;
    const auto *ME = dyn_cast<MemberExpr>(Pointer->IgnoreParenImpCasts());
    if (!ME)
      return false;
    // `this->p`, or `(*this).p`.
    const Expr *Base = ME->getBase()->IgnoreParens();
    if (const auto *UO = dyn_cast<UnaryOperator>(Base);
        !ME->isArrow() && UO && UO->getOpcode() == UO_Deref)
      Base = UO->getSubExpr();
    if (!isThis(Base))
      return false;
    const auto *Field = dyn_cast<FieldDecl>(ME->getMemberDecl());
    return Field && Field->getType()->isObjectPointerType() &&
           Field->getParent()->getCanonicalDecl() == Owner->getCanonicalDecl();
  }

  /// Adds the Overflow obligation of signed addition, subtraction,
  /// multiplication, negation or increment computed in \p T, unless -fwrapv
  /// defines them. \p BO is the operation, if it is binary. (The overflow
  /// patterns that may be excluded for unary operations are unsigned.)
  void addOverflow(SourceLocation Loc, QualType T,
                   const BinaryOperator *BO = nullptr) {
    if (Ctx.getLangOpts().isSignedOverflowDefined())
      return;
    Mechanism By = Mechanism::None;
    if (trappedBySignedOverflowCheck(T, Loc, BO))
      By = Mechanism::Sanitizer;
    // An excluded overflow pattern is not checked by -ftrapv either, nor is
    // code emitted in other functions, which may be compiled without it.
    else if (!EmittedElsewhere && Traps.trappedByTrapv() &&
             !(BO && BO->hasExcludedOverflowPattern()))
      By = Mechanism::Trapv;
    add(ObligationCategory::Overflow, Loc, By);
  }

  /// \returns whether the signed-integer-overflow sanitizer stops the
  /// program when the operation \p BO (null for a unary one), computed in
  /// \p T at \p Loc, overflows.
  bool trappedBySignedOverflowCheck(QualType T, SourceLocation Loc,
                                    const BinaryOperator *BO) const {
    // Atomic compound assignments, excluded overflow patterns and ignored
    // types are not checked.
    if (BO && (BO->hasExcludedOverflowPattern() ||
               BO->getLHS()->getType()->isAtomicType()))
      return false;
    return !Ctx.isTypeIgnoredBySanitizer(SanitizerKind::SignedIntegerOverflow,
                                         T) &&
           trappedBy(SanitizerKind::SignedIntegerOverflow, Loc);
  }

  void addConversion(SourceLocation Loc) {
    add(ObligationCategory::Conversion, Loc,
        trappedBy(SanitizerKind::FloatCastOverflow, Loc) ? Mechanism::Sanitizer
                                                         : Mechanism::None);
  }

  /// \returns whether the sanitizer checks \p Kinds stop the program at
  /// \p Loc. Code that is emitted elsewhere than in the function it is
  /// written in (default arguments, blocks) is assumed not to be checked.
  bool trappedBy(SanitizerMask Kinds, SourceLocation Loc) const {
    return !EmittedElsewhere && Traps.trappedBySanitizer(Kinds, Loc);
  }

  /// \returns whether the null sanitizer checks loads and stores of an object
  /// of type \p T.
  static bool isCheckedAccess(QualType T) {
    return !T.isVolatileQualified() && !T->isAnyComplexType() &&
           !T->isArrayType() && !T->isAtomicType() &&
           T.getAddressSpace() == LangAS::Default;
  }

  struct FileLocation {
    unsigned File;
    unsigned Line;
    unsigned Column;
    uint64_t Expansion;
  };

  /// \returns the location obligations and calls at \p Loc are keyed by, if
  /// it has one. Code written in a macro argument is attributed to where the
  /// argument is written, and code in a macro body to where the macro is
  /// expanded, so every expansion counts.
  std::optional<FileLocation> locate(SourceLocation Loc) {
    uint64_t Expansion = getExpansionKey(Loc);
    Loc = SM.getFileLoc(Loc);
    if (Loc.isInvalid())
      return std::nullopt;
    auto [FID, Offset] = SM.getDecomposedLoc(Loc);
    return FileLocation{fileIndex(FID), SM.getLineNumber(FID, Offset),
                        SM.getColumnNumber(FID, Offset), Expansion};
  }

  /// \returns what identifies the chain of macro expansions \p Loc comes
  /// from (Obligation::Expansion): a hash of where its token is written and
  /// of where each enclosing expansion is written, as paths, lines and
  /// columns, so it is the same in every translation unit. A token written
  /// in the scratch space (pasted with `##`) or on the command line (`-D`)
  /// is hashed by its spelling instead: where it is there depends on the
  /// translation unit. 0 if \p Loc is not in a macro.
  uint64_t getExpansionKey(SourceLocation Loc) {
    if (!Loc.isMacroID())
      return 0;
    auto [It, Inserted] = ExpansionKeys.try_emplace(Loc.getRawEncoding(), 0);
    if (!Inserted)
      return It->second;
    SmallString<256> Chain;
    llvm::raw_svector_ostream OS(Chain);
    auto Add = [&](SourceLocation L) {
      L = SM.getSpellingLoc(L);
      if (L.isInvalid())
        return;
      if (SM.isWrittenInScratchSpace(L) || SM.isWrittenInCommandLineFile(L)) {
        SmallString<32> Buffer;
        OS << Lexer::getSpelling(L, Buffer, SM, Ctx.getLangOpts()) << ';';
        return;
      }
      auto [FID, Offset] = SM.getDecomposedLoc(L);
      OS << getPath(FID) << ':' << SM.getLineNumber(FID, Offset) << ':'
         << SM.getColumnNumber(FID, Offset) << ';';
    };
    SourceLocation L = Loc;
    for (; L.isMacroID(); L = SM.getImmediateExpansionRange(L).getBegin())
      Add(L);
    Add(L);
    uint64_t Key = llvm::xxh3_64bits(Chain);
    return It->second = Key ? Key : 1;
  }

  /// \returns whether the obligation was added, i.e. it has a location.
  bool add(ObligationCategory Category, SourceLocation Loc,
           Mechanism By = Mechanism::None) {
    std::optional<FileLocation> L = locate(Loc);
    if (!L)
      return false;
    Obligation O{Category, L->File, L->Line, L->Column};
    O.Expansion = L->Expansion;
    O.Ordinal = Ordinals[{O.Category, O.File, O.Line, O.Column, O.Expansion}]++;
    O.By = By;
    Out.Obligations.push_back(O);
    return true;
  }

  /// \returns the index of the file \p FID in Out.Files. A file included
  /// more than once has a single index, so its obligations are numbered by
  /// one ordinal sequence and stay distinct.
  unsigned fileIndex(FileID FID) {
    auto [It, Inserted] = FileIndices.try_emplace(FID, 0);
    if (!Inserted)
      return It->second;
    llvm::StringRef Path = getPath(FID);
    auto [PathIt, NewPath] = PathIndices.try_emplace(Path, Out.Files.size());
    if (NewPath)
      Out.Files.push_back(Path.str());
    return It->second = PathIt->second;
  }

  /// \returns the path of the file \p FID, by real path when it is known.
  llvm::StringRef getPath(FileID FID) {
    auto [It, Inserted] = Paths.try_emplace(FID);
    if (!Inserted)
      return It->second;
    SmallString<256> Path;
    if (OptionalFileEntryRef FE = SM.getFileEntryRefForID(FID)) {
      Path = FE->getFileEntry().tryGetRealPathName();
      if (Path.empty()) {
        Path = FE->getName();
        llvm::sys::fs::make_absolute(Path);
        llvm::sys::path::remove_dots(Path, /*remove_dot_dot=*/true);
      }
    } else {
      Path = SM.getBufferName(SM.getLocForStartOfFile(FID));
    }
    return It->second = Path.str().str();
  }

  ASTContext &Ctx;
  const SourceManager &SM;
  TrapOracle &Traps;
  LibraryChecks &Library;
  SafeBuffersModel &SafeBuffers;
  LifetimeSafetyModel &Lifetimes;
  SaferCppModel &SaferCpp;
  SystemCodeScanner &System;
  NullabilityModel &Nullability;
  llvm::function_ref<std::optional<EntityId>(const NamedDecl *)> AddEntity;
  UnsafetyScoreEntitySummary &Out;
  const NamedDecl *Root = nullptr;
  /// How the contributor sees the declarations it uses (see
  /// UnsafetyScoreEntitySummary::Views).
  std::set<NullabilityView> Views;
  /// See UnsafetyScoreEntitySummary::OpenNonNull.
  std::set<DeclarationLocation> OpenNonNull;
  /// The declarations (canonical) whose view noteView recorded.
  llvm::DenseSet<const NamedDecl *> Viewed;
  /// The classes whose fields noteRecordViews recorded.
  llvm::DenseSet<const RecordDecl *> RecordsViewed;
  /// The entities of the parameters of the current contributor, by index,
  /// that what it relies on assumes.
  llvm::DenseMap<EntityId, unsigned> OwnParams;
  /// The blocks that are called where they are created.
  llvm::DenseSet<const BlockExpr *> BlocksCalledAtOnce;
  /// The function or block whose return statements are being traversed.
  const Decl *ReturnContext = nullptr;
  /// The owner class whose member function the current contributor is, if
  /// it trusts the class to keep its pointer fields valid
  /// (Mechanism::OwnerInvariant), and its entity.
  const CXXRecordDecl *Owner = nullptr;
  std::optional<EntityId> OwnerId;
  /// The functions whose escape the current contributor is charged for.
  llvm::DenseSet<const FunctionDecl *> EscapedFunctions;
  /// The aggregate initializations (semantic forms) and default
  /// constructions charged already.
  llvm::DenseSet<const Expr *> AggregateInits;
  llvm::DenseSet<const CXXConstructExpr *> CheckedConstructions;
  /// The Null obligations of the current contributor: the dereference, the
  /// pointer it dereferences, and the index of the obligation in Out; or, for
  /// a conversion to a pointer declared non-null, the value converted (twice)
  /// and the index.
  std::vector<std::tuple<const Expr *, const Expr *, size_t>> NullObligations;
  /// The Lifetime obligations of the current contributor, likewise.
  std::vector<std::tuple<const Expr *, const Expr *, size_t>>
      LifetimeObligations;
  /// The Bounds obligations of indexing a pointer or of arithmetic on it in
  /// the current contributor: the pointer, and the index of the obligation.
  std::vector<std::pair<const Expr *, size_t>> BoundsObligations;
  /// The Cast obligations of the current contributor: the cast, and the
  /// index of the obligation.
  std::vector<std::pair<const CastExpr *, size_t>> CastObligations;
  /// The casts an explicit cast is made of.
  llvm::DenseSet<const CastExpr *> ExplicitCastSteps;
  /// The Union obligations of the current contributor: the member read (a
  /// member access, or `.*` or `->*`), and the index of the obligation.
  std::vector<std::pair<const Expr *, size_t>> UnionObligations;
  /// The member accesses that are assigned, which make a union member
  /// active rather than read it.
  llvm::DenseSet<const Expr *> UnionWrites;
  /// The constructions of the bases and members of the object the current
  /// contributor, a constructor, constructs (and of the object itself, by a
  /// delegating constructor).
  llvm::DenseSet<const CXXConstructExpr *> ThisConstructions;
  std::vector<PendingCall> PendingCalls;
  /// The expressions naming the callee of a call.
  llvm::DenseSet<const Expr *> CalleeReferences;
  /// The lambdas that are called where they are created.
  llvm::DenseSet<const LambdaExpr *> CalledAtOnce;
  std::set<EntityId> AddressTaken;
  /// The full-expression containing each dereference with a Lifetime
  /// obligation.
  llvm::DenseMap<const Expr *, const Expr *> FullExpressionOf;
  /// The member call each dereference is the object of, if any.
  llvm::DenseMap<const Expr *, const CXXMemberCallExpr *> CallOn;
  /// The full-expression being traversed, if any.
  const Expr *FullExpression = nullptr;
  /// Dereferences that do not access the object, as `*p` in C's `&*p`.
  llvm::DenseSet<const Expr *> NotAccessed;
  /// Expressions whose value is loaded, or that are stored to, without their
  /// parentheses.
  llvm::DenseSet<const Expr *> LoadedOrStored;
  /// Expressions whose value is loaded, or that are stored to, as written.
  llvm::DenseSet<const Expr *> AccessedDirectly;
  /// How many enclosing default arguments and blocks there are.
  unsigned EmittedElsewhere = 0;
  const NamedDecl *NameDecl = nullptr;
  llvm::DenseMap<FileID, unsigned> FileIndices;
  llvm::DenseMap<FileID, std::string> Paths;
  llvm::DenseMap<SourceLocation::UIntTy, uint64_t> ExpansionKeys;
  llvm::StringMap<unsigned> PathIndices;
  llvm::DenseMap<
      std::tuple<ObligationCategory, unsigned, unsigned, unsigned, uint64_t>,
      unsigned>
      Ordinals;
  llvm::DenseMap<std::tuple<unsigned, unsigned, unsigned, uint64_t>, unsigned>
      CallOrdinals;
};

class UnsafetyScoreExtractor final : public TUSummaryExtractor {
public:
  using TUSummaryExtractor::TUSummaryExtractor;

private:
  void HandleTranslationUnit(ASTContext &Ctx) override {
    TrapOracle Traps(Ctx, SummaryBuilder.getCodeGenOptions());
    LibraryChecks Library(Ctx);
    SafeBuffersModel SafeBuffers(Ctx, SummaryBuilder.getPreprocessor());
    LifetimeSafetyModel Lifetimes(Ctx);
    SaferCppModel SaferCpp(Ctx);
    SystemCodeScanner System(Ctx.getSourceManager());
    NullabilityModel Nullability(Ctx);
    extractAndAddSummaries(
        *this, SummaryBuilder, Ctx,
        [&](const std::vector<const NamedDecl *> &Decls) {
          auto Summary = std::make_unique<UnsafetyScoreEntitySummary>();
          auto AddEntity = [this](const NamedDecl *D) { return addEntity(D); };
          ObligationCollector Collector(Ctx, Traps, Library, SafeBuffers,
                                        Lifetimes, SaferCpp, System,
                                        Nullability, AddEntity, *Summary);
          for (const NamedDecl *D : Decls)
            Collector.collect(D);
          Collector.finish();
          return Summary;
        },
        UnsafetyScoreEntitySummary::Name,
        // System headers are not the code being scored.
        /*ExtractFromSystemHeaders=*/false);
  }
};

} // namespace

static TUSummaryExtractorRegistry::Add<UnsafetyScoreExtractor>
    RegisterExtractor(UnsafetyScoreEntitySummary::Name,
                      "Extract operations that may have undefined behavior");

namespace clang::ssaf {
// NOLINTNEXTLINE(misc-use-internal-linkage)
volatile int UnsafetyScoreExtractorAnchorSource = 0;
} // namespace clang::ssaf
