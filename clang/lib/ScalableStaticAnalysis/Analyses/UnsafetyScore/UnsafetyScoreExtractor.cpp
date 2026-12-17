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
#include "UnsafetyScoreCalls.h"
#include "UnsafetyScoreCasts.h"
#include "UnsafetyScoreExtractionConfig.h"
#include "UnsafetyScoreLibrary.h"
#include "UnsafetyScoreLifetime.h"
#include "UnsafetyScoreNonNull.h"
#include "UnsafetyScoreNullability.h"
#include "UnsafetyScoreParameters.h"
#include "UnsafetyScoreSafeBuffers.h"
#include "UnsafetyScoreSystem.h"
#include "UnsafetyScoreToolchain.h"
#include "UnsafetyScoreUtils.h"
#include "UnsafetyScoreWebKit.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/DynamicRecursiveASTVisitor.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/AST/ExprConcepts.h"
#include "clang/AST/ExprObjC.h"
#include "clang/AST/StmtCXX.h"
#include "clang/AST/TypeLoc.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LifetimeAnnotations.h"
#include "clang/Basic/Builtins.h"
#include "clang/Basic/CodeGenOptions.h"
#include "clang/Basic/SourceManager.h"
#include "clang/Basic/TargetInfo.h"
#include "clang/Lex/HeaderSearch.h"
#include "clang/Lex/Lexer.h"
#include "clang/Lex/Preprocessor.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Core/ASTEntityMapping.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityIdTable.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityName.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/ExtractorRegistry.h"
#include "clang/ScalableStaticAnalysis/Core/TUSummary/TUSummaryExtractor.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/SaveAndRestore.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/xxhash.h"
#include <algorithm>
#include <bitset>
#include <map>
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

/// \returns whether \p E is `self` (in a block), which nothing but the
/// method it is in can free.
bool isSelf(const Expr *E) {
  const auto *DRE = dyn_cast<DeclRefExpr>(E->IgnoreParenImpCasts());
  return DRE && isa<ImplicitParamDecl>(DRE->getDecl());
}

/// \returns whether \p E is `p->` for an `operator->` of the library whose
/// precondition is charged, as that of `*` is; any other merely returns a
/// pointer, which the member access dereferences.
bool isChargedArrow(const Expr *E) {
  const auto *Call = dyn_cast<CXXOperatorCallExpr>(E->IgnoreParenImpCasts());
  return Call && Call->getOperator() == OO_Arrow &&
         !getLibraryPrecondition(Call).empty();
}

/// \returns the field \p E designates if it is `this->m` (or `m`,
/// `(*this).m`) for a field m that \p Owner declares itself.
const FieldDecl *getFieldOfThis(const Expr *E, const CXXRecordDecl &Owner) {
  const auto *ME = dyn_cast<MemberExpr>(E->IgnoreParenImpCasts());
  if (!ME)
    return nullptr;
  // `this->p`, or `(*this).p`.
  const Expr *Base = ME->getBase()->IgnoreParens();
  if (const auto *UO = dyn_cast<UnaryOperator>(Base);
      !ME->isArrow() && UO && UO->getOpcode() == UO_Deref)
    Base = UO->getSubExpr();
  if (!isThis(Base))
    return nullptr;
  const auto *Field = dyn_cast<FieldDecl>(ME->getMemberDecl());
  return Field && Field->getParent()->getCanonicalDecl() ==
                      Owner.getCanonicalDecl()
             ? Field
             : nullptr;
}

/// \returns whether \p RD says it owns what its pointer fields point to:
/// `[[gsl::Owner]]` or Swift's (former) `SWIFT_SELF_CONTAINED`, which is
/// `swift_attr("import_owned")`. Only \p RD itself is asked (as an
/// instantiation of a template so annotated is, too), not the template it
/// specializes as lifetimes::isGslOwnerType does: an explicit or partial
/// specialization is a class of its own, which says nothing unless
/// annotated.
bool isAnnotatedOwnerClass(const CXXRecordDecl *RD) {
  if (RD->isUnion() || RD->isLambda())
    return false;
  return RD->hasAttr<OwnerAttr>() ||
         llvm::any_of(RD->specific_attrs<SwiftAttrAttr>(),
                      [](const SwiftAttrAttr *A) {
                        return A->getAttribute() == "import_owned";
                      });
}

/// \returns whether \p RD is annotated as owning what its pointer fields
/// point to (isAnnotatedOwnerClass), or the extraction configuration says
/// so (owner_types). A class of the configuration is only trusted to keep
/// them alive, not to keep them non-null (smart pointers may be null).
bool isOwnerClass(const CXXRecordDecl *RD,
                  const SmartPointerKnowledge &Pointers) {
  if (RD->isUnion() || RD->isLambda())
    return false;
  return isAnnotatedOwnerClass(RD) || Pointers.kindOf(RD).Owner;
}

/// \returns whether a jump may reach into \p S: whether it contains a label,
/// or a case of a switch outside it (as CodeGenFunction::ContainsLabel).
bool containsLabel(const Stmt *S, bool IgnoreCases = false) {
  if (!S)
    return false;
  if (isa<LabelStmt>(S) || (isa<SwitchCase>(S) && !IgnoreCases))
    return true;
  IgnoreCases = IgnoreCases || isa<SwitchStmt>(S);
  return llvm::any_of(S->children(), [&](const Stmt *Child) {
    return containsLabel(Child, IgnoreCases);
  });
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
  bool TraverseInitListExpr(const InitListExpr *E) override {
    return traverseSemanticForm(*this, E);
  }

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

/// Finds, in one scan of the whole body of a function or block (lambdas and
/// blocks in it included), the values each local pointer variable is
/// assigned, and the variables that may change otherwise (isFreshLocal):
/// every use of a variable must load its value, or be the left-hand side of
/// an assignment whose result is only loaded or discarded
/// (noteUnaliasedResults), or capture it by reference in a lambda, whose
/// body is scanned too. Anything else, taking its address, binding a
/// reference to it, passing it by reference, incrementing it, means the
/// variable may hold something else.
class FreshLocalFinder : public ConstDynamicRecursiveASTVisitor {
public:
  FreshLocalFinder() {
    ShouldVisitTemplateInstantiations = true;
    ShouldVisitImplicitCode = true;
  }

  bool VisitStmt(const Stmt *S) override {
    noteUnaliasedResults(S, Unaliased);
    return true;
  }
  bool VisitImplicitCastExpr(const ImplicitCastExpr *ICE) override {
    if (ICE->getCastKind() == CK_LValueToRValue)
      Allowed.insert(ICE->getSubExpr()->IgnoreParens());
    return true;
  }
  bool VisitBinaryOperator(const BinaryOperator *BO) override {
    const auto *DRE = dyn_cast<DeclRefExpr>(BO->getLHS()->IgnoreParens());
    const auto *V = DRE ? dyn_cast<VarDecl>(DRE->getDecl()) : nullptr;
    if (BO->getOpcode() != BO_Assign || !V || !isCandidate(V) ||
        (BO->isGLValue() && !Unaliased.contains(BO)))
      return true;
    Assigned[V].push_back(BO->getRHS());
    Allowed.insert(DRE);
    return true;
  }
  bool TraverseLambdaExpr(const LambdaExpr *L) override {
    for (auto [C, Init] : llvm::zip(L->captures(), L->capture_inits()))
      if (Init && C.capturesVariable() && C.getCaptureKind() == LCK_ByRef)
        Allowed.insert(Init->IgnoreParens());
    return ConstDynamicRecursiveASTVisitor::TraverseLambdaExpr(L);
  }
  bool VisitDeclRefExpr(const DeclRefExpr *DRE) override {
    const auto *V = dyn_cast<VarDecl>(DRE->getDecl());
    if (V && isCandidate(V) && !Allowed.contains(DRE))
      Changed.insert(V);
    return true;
  }

  /// The values each variable is assigned.
  llvm::DenseMap<const VarDecl *, llvm::SmallVector<const Expr *, 1>> Assigned;
  /// The variables that may change other than by those assignments.
  llvm::DenseSet<const VarDecl *> Changed;

private:
  static bool isCandidate(const VarDecl *V) {
    return V->hasLocalStorage() && V->getType()->isPointerType();
  }

  llvm::DenseSet<const Expr *> Allowed;
  llvm::DenseSet<const Expr *> Unaliased;
};

/// Finds whether a declaration has an expression (a default argument, an
/// argument of an attribute or of a template in a type) or names a
/// declaration as a template argument: all a collector may record about a
/// declaration of a function that has no body. Traverses at least what the
/// collector does.
class DeclarationContentFinder : public ConstDynamicRecursiveASTVisitor {
public:
  DeclarationContentFinder() { ShouldVisitTemplateInstantiations = true; }

  bool TraverseStmt(const Stmt *S) override {
    Found = Found || S;
    return !Found;
  }
  bool TraverseTemplateArgumentLoc(const TemplateArgumentLoc &TAL) override {
    Found =
        Found || TAL.getArgument().getKind() == TemplateArgument::Declaration;
    return !Found &&
           ConstDynamicRecursiveASTVisitor::TraverseTemplateArgumentLoc(TAL);
  }

  bool Found = false;
};

/// \returns whether collecting the declarations \p Decls of a contributor
/// provably records nothing and adds no entity, so that the summary is empty
/// and need not be collected: they are declarations of a function that has
/// no body here (most contributors of a translation unit), nothing in them
/// is recorded, and the function is not a member function of an owner class
/// (whose entity collect adds).
bool collectsNothing(llvm::ArrayRef<const NamedDecl *> Decls,
                     const SmartPointerKnowledge &Pointers) {
  for (const NamedDecl *D : Decls) {
    const auto *FD = dyn_cast<FunctionDecl>(D);
    if (!FD || FD->doesThisDeclarationHaveABody())
      return false;
    DeclarationContentFinder Finder;
    Finder.TraverseDecl(D);
    if (Finder.Found)
      return false;
  }
  const auto *MD = dyn_cast<CXXMethodDecl>(Decls[0]);
  return !MD || !MD->isInstance() || !isOwnerClass(MD->getParent(), Pointers);
}

/// \returns whether \p FD is the call operator of a type-erased callable,
/// as `std::function`, whose callee is not known.
bool isTypeErasedCall(const FunctionDecl *FD) {
  const auto *MD = dyn_cast<CXXMethodDecl>(FD);
  if (!MD || MD->getOverloadedOperator() != OO_Call)
    return false;
  const CXXRecordDecl *RD = MD->getParent();
  if (lifetimes::isStdCallableWrapperType(RD))
    return true;
  return llvm::is_contained({"copyable_function", "function_ref"},
                            getStdClassName(RD));
}

bool isLambdaCallOperator(const FunctionDecl *FD) {
  const auto *MD = dyn_cast<CXXMethodDecl>(FD);
  return MD && MD->getParent()->isLambda() &&
         MD->getOverloadedOperator() == OO_Call;
}

/// \returns the call operator that \p FD, if it is the static invoker of a
/// lambda (the function a captureless lambda converts to a function pointer
/// of), forwards to: for a generic lambda, the specialization with the
/// invoker's template arguments; otherwise \p FD. The invoker has no code
/// of its own: a call through it, or its address, is the call operator's
/// (`call<+[](int *p) { ... }>(q)`).
const FunctionDecl *getInvokedFunction(const FunctionDecl *FD) {
  const auto *MD = dyn_cast<CXXMethodDecl>(FD);
  if (!MD || !MD->isLambdaStaticInvoker())
    return FD;
  CXXMethodDecl *CallOp = MD->getParent()->getLambdaCallOperator();
  if (!CallOp)
    return FD;
  FunctionTemplateDecl *Template = CallOp->getDescribedFunctionTemplate();
  if (!Template)
    return CallOp;
  const TemplateArgumentList *Args = MD->getTemplateSpecializationArgs();
  llvm::FoldingSetInsertToken InsertPos;
  FunctionDecl *Spec =
      Args ? Template->findSpecialization(Args->asArray(), InsertPos) : nullptr;
  return Spec ? Spec : FD;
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

/// \returns whether \p FD is a const member function of a view (isViewType),
/// whose dereferences of the pointer fields of the view are accesses through
/// it: they are exported for the object, as Opaque exports that each call
/// pays.
bool isViewAccessor(const FunctionDecl *FD) {
  const auto *MD = dyn_cast<CXXMethodDecl>(FD);
  return MD && MD->isConst() && exportsForObject(MD) &&
         isViewType(MD->getFunctionObjectParameterType());
}

/// \returns whether \p FD may export obligations: it has a parameter that
/// may carry what a caller-only obligation depends on (mayCarry), may export
/// obligations about the object it is called on (exportsForObject), or is the
/// call operator of a lambda, whose captures may be what it dereferences.
bool mayExport(const FunctionDecl *FD) {
  const ASTContext &Ctx = FD->getASTContext();
  return isLambdaCallOperator(FD) || exportsForObject(FD) ||
         llvm::any_of(FD->parameters(), [&](const ParmVarDecl *P) {
           return mayCarry(P->getType(), Ctx);
         });
}

/// The paths of the files of a translation unit and the keys of its macro
/// expansions, which the summaries refer to. Shared by the contributors of a
/// translation unit: finding a real path takes system calls.
class SourcePaths {
public:
  explicit SourcePaths(const ASTContext &Ctx)
      : SM(Ctx.getSourceManager()), LangOpts(Ctx.getLangOpts()) {}

  /// \returns the path of the file \p FID, by real path when it is known:
  /// that the file system resolves its name to (the file a virtual file
  /// system overlay maps a made-up name to, say), or that the file manager
  /// knows.
  llvm::StringRef getPath(FileID FID) {
    auto [It, Inserted] = Paths.try_emplace(FID);
    if (!Inserted)
      return It->second;
    SmallString<256> Path;
    if (OptionalFileEntryRef FE = SM.getFileEntryRefForID(FID)) {
      if (SM.getFileManager().getVirtualFileSystem().getRealPath(FE->getName(),
                                                                 Path))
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
        OS << Lexer::getSpelling(L, Buffer, SM, LangOpts) << ';';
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

private:
  const SourceManager &SM;
  const LangOptions &LangOpts;
  llvm::DenseMap<FileID, std::string> Paths;
  llvm::DenseMap<SourceLocation::UIntTy, uint64_t> ExpansionKeys;
};

/// Collects the obligations of one contributor.
class ObligationCollector : public ConstDynamicRecursiveASTVisitor {
  /// An argument of a call, as it is known while traversing.
  struct PendingArgument {
    const Expr *Arg;
    /// The parameter it initializes, and its type.
    unsigned Param;
    QualType ParamType;
    /// For a call whose callee may not be known, the declaration whose
    /// `noescape` on the parameter is trusted unchecked, if any
    /// (CallArgument::NoEscape).
    std::optional<EntityId> NoEscape = std::nullopt;
    /// Whether the parameter is given a part of what Arg designates (a base
    /// or member an implicit copy constructor copies): an argument only
    /// computed from it (CallArgument::ForwardsOpaque).
    bool Part = false;
  };
  /// A call recorded in Out.Calls, whose arguments are yet to be decided.
  struct PendingCall {
    /// Its index in Out.Calls.
    size_t Index = 0;
    /// The call or construction.
    const Expr *Call = nullptr;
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
    /// Whether the callee may store into the object (it is not a `const`
    /// method), which only matters then.
    bool StoresIntoObject = false;
    /// Whether the callee is an accessor of a view (isViewAccessor), which
    /// exports what it accesses through the object.
    bool AccessesThroughObject = false;
    /// Whether its callee may not be known: it is indirect, or the link unit
    /// may not define it (the translation unit, part of the link unit, does
    /// not; for a virtual call, the method it names, whose override family
    /// the whole-program step looks up), so that what the arguments pass is
    /// recorded (CallArgument::IfUnknown), charged if no definition is found.
    bool Unknown = false;
    /// For a construction, the one whose object it constructs (itself, or
    /// the construction by an implicit constructor that makes it), whose
    /// storage decides its Into exports.
    const CXXConstructExpr *Constructs = nullptr;
  };
  /// Which level of indirection of a value an obligation is about.
  enum class ValueLevel {
    /// The outer level of a pointer: what its value points to.
    Pointer,
    /// The outer level of a reference: the object the glvalue designates.
    Object,
    /// A level below the outer one, or of what a class holds: what the
    /// value of the expression depends on decides nothing about it.
    Inner,
  };
  /// An obligation about a level of indirection of a value, rather than
  /// about an operation on it: of what escapes.
  struct ValueObligation {
    /// What it is about: one value, or each of those one store stores (the
    /// elements of a braced list), which are then of no single level.
    llvm::SmallVector<const Expr *, 1> Values;
    ValueLevel Level;
    /// Its index in Out.Obligations.
    size_t Index;
    /// For an Escape obligation, whether it stores into the object a member
    /// function is called on (ExportKind::Into).
    bool IntoThis = false;
  };

public:
  ObligationCollector(
      ASTContext &Ctx, TrapOracle &Traps, LibraryChecks &Library,
      SafeBuffersModel &SafeBuffers, LifetimeSafetyModel &Lifetimes,
      SaferCppModel &SaferCpp, const SmartPointerKnowledge &Pointers,
      const SystemRoots &System, PointerHolders &Holders, SourcePaths &Paths,
      bool RelaxedAliasing,
      llvm::function_ref<std::optional<EntityId>(const NamedDecl *)> AddEntity,
      llvm::function_ref<std::optional<EntityId>(llvm::StringRef)>
          AddUnknownCallee,
      UnsafetyScoreEntitySummary &Out)
      : Ctx(Ctx), SM(Ctx.getSourceManager()), Traps(Traps), Library(Library),
        SafeBuffers(SafeBuffers), Lifetimes(Lifetimes), SaferCpp(SaferCpp),
        Pointers(Pointers), System(System), Holders(Holders), Paths(Paths),
        RelaxedAliasing(RelaxedAliasing), AddEntity(AddEntity),
        AddUnknownCallee(AddUnknownCallee), Out(Out) {
    ShouldVisitTemplateInstantiations = true;
    ShouldVisitImplicitCode = false;
  }

  /// Completes the summary once every declaration of the contributor is
  /// collected.
  void finish() {
    Out.AddressTaken.assign(AddressTaken.begin(), AddressTaken.end());
    // The declarations some obligation still trusts.
    llvm::DenseSet<EntityId> Trusted;
    auto Note = [&](const Obligation &O) {
      if (trustsDeclaration(O.By) && O.Trusts)
        Trusted.insert(*O.Trusts);
    };
    llvm::for_each(Out.Obligations, Note);
    for (const CallSite &C : Out.Calls)
      for (const CallArgument &A : C.Arguments)
        if (A.NoEscape)
          Trusted.insert(*A.NoEscape);
    llvm::copy_if(
        TrustedDeclarations, std::back_inserter(Out.TrustedDeclarations),
        [&](const TrustedDeclaration &D) { return Trusted.contains(D.Decl); });
  }

  /// \returns the paths of the files the summary refers to by index, whose
  /// entities its Files are to be.
  llvm::ArrayRef<std::string> getFiles() const { return Files; }

  void collect(const NamedDecl *Contributor) {
    // The standard library and other system code are not the code being
    // scored; their preconditions are charged where they are used.
    if (System.isSystem(Contributor))
      return;
    // A local variable is charged in its enclosing function.
    if (const auto *VD = dyn_cast<VarDecl>(Contributor);
        VD && VD->isLocalVarDecl())
      return;
    const auto *FD = dyn_cast<FunctionDecl>(Contributor);
    if (FD && FD->isImmediateFunction())
      return;
    Root = Contributor;
    if (!SawContributor) {
      SawContributor = true;
      Out.Internal = hasInternalLinkage(Contributor);
    }
    if (FD && FD->doesThisDeclarationHaveABody()) {
      addDefinition(FD);
    }
    if (const auto *RD = dyn_cast<CXXRecordDecl>(Contributor);
        RD && RD->isThisDeclarationADefinition() && isOwnerClass(RD, Pointers))
      if (std::optional<FileLocation> L = locate(RD->getLocation()))
        Out.OwnerInvariant = {L->File, L->Line, L->Column, L->Expansion};
    Traps.enter(Contributor);
    NullObligations.clear();
    DivisorObligations.clear();
    LifetimeObligations.clear();
    BoundsObligations.clear();
    CastObligations.clear();
    UnionObligations.clear();
    ValueObligations.clear();
    ParamEscapes.clear();
    NotOwnConstructions.clear();
    StaticConstructions.clear();
    UnionWrites.clear();
    CallOn.clear();
    PendingCalls.clear();
    ThisConstructions.clear();
    ReturnContext = FD;
    // Constructors and destructors run while the fields may not hold what
    // the class owns, and a coroutine may resume once the object is gone. A
    // class of a system header is not trusted for what the scored code
    // defines for it (nor could a report locate it).
    Owner = nullptr;
    OwnerId.reset();
    OwnerKeepsNonNull = false;
    InCoroutine = FD && FD->doesThisDeclarationHaveABody() &&
                  isa<CoroutineBodyStmt>(FD->getBody());
    const auto *Method = dyn_cast_or_null<CXXMethodDecl>(FD);
    ThisAlive = Method && Method->isImplicitObjectMemberFunction() &&
                !isa<CXXConstructorDecl, CXXDestructorDecl>(Method) &&
                !Method->getParent()->isLambda();
    if (const auto *MD = dyn_cast_or_null<CXXMethodDecl>(FD);
        MD && MD->isInstance() &&
        !isa<CXXConstructorDecl, CXXDestructorDecl>(MD) &&
        !isa_and_nonnull<CoroutineBodyStmt>(MD->getBody()) &&
        isOwnerClass(MD->getParent(), Pointers) &&
        !System.isSystem(MD->getParent()))
      if ((OwnerId = AddEntity(MD->getParent()))) {
        Owner = MD->getParent();
        OwnerKeepsNonNull = isAnnotatedOwnerClass(Owner);
      }
    if (const auto *Ctor = dyn_cast_or_null<CXXConstructorDecl>(FD))
      for (const CXXCtorInitializer *Init : Ctor->inits())
        if (const auto *Construct = dyn_cast_if_present<CXXConstructExpr>(
                Init->getInit() ? Init->getInit()->IgnoreImplicit() : nullptr))
          ThisConstructions.insert(Construct);
    size_t FirstObligation = Out.Obligations.size();
    TraverseDecl(Contributor);
    // A coroutine's frame keeps its parameters, and the object it is called
    // on, until it is destroyed, which may be once the caller's objects are
    // gone.
    if (FD && FD->doesThisDeclarationHaveABody() &&
        isa<CoroutineBodyStmt>(FD->getBody()))
      addCoroutineEscapes(*FD);
    // The initializers Sema adds (of bases and members a constructor does
    // not initialize itself) make calls too. Those of default member
    // initializers are charged to the class.
    if (const auto *Ctor = dyn_cast<CXXConstructorDecl>(Contributor)) {
      for (const CXXCtorInitializer *Init : Ctor->inits())
        if (!Init->isWritten())
          TraverseStmt(Init->getInit());
      if (Ctor->doesThisDeclarationHaveABody())
        addFieldInitializationConversions(*Ctor);
      // The bases and members it initializes are those of an object that
      // outlives it. Default member initializers are the class's.
      for (const CXXCtorInitializer *Init : Ctor->inits()) {
        QualType Target;
        if (const FieldDecl *F = Init->getAnyMember())
          Target = F->getType();
        else if (Init->isBaseInitializer())
          Target = QualType(Init->getBaseClass(), 0);
        if (!Target.isNull() && Init->getInit() &&
            !isa<CXXDefaultInitExpr>(Init->getInit()))
          addEscapes(Init->getInit(), Target,
                     Init->isWritten() ? Init->getSourceLocation()
                                       : Ctor->getLocation(),
                     /*IntoThis=*/true);
      }
    }

    DereferenceSites Sites;
    for (auto [Site, Pointer, Index] : NullObligations)
      Sites.try_emplace(Site, Pointer);
    // What the calls know about their pointer arguments, and what is known
    // about the pointers the Null obligations are about.
    llvm::SmallVector<const Expr *> Values;
    llvm::SmallVector<const Expr *> Borrows;
    for (const PendingCall &Call : PendingCalls) {
      if (Call.EmittedElsewhere)
        continue;
      for (const PendingArgument &Arg : Call.Args)
        if (isPointerLike(Arg.ParamType) || isViewType(Arg.ParamType))
          Borrows.push_back(Arg.Arg);
    }
    for (auto [Site, Pointer, Index] : NullObligations)
      Values.push_back(Pointer);
    NonNullResults NonNull =
        analyzeNonNull(FD, Sites, Values, Ctx, isDeclaredNonNull, Pointers);
    for (auto [Site, Pointer, Index] : NullObligations) {
      Obligation &O = Out.Obligations[Index];
      if (NonNull.Dereferences.contains(Site) ||
          NonNull.Values.contains(Pointer)) {
        // A check wins over the owner invariant, and over the hardening of a
        // smart pointer.
        O.By = Mechanism::KnownNonNull;
        O.Trusts.reset();
      }
    }
    Sites.clear();
    for (auto [Site, Divisor, Index] : DivisorObligations)
      Sites.try_emplace(Site, Divisor);
    llvm::DenseSet<const Expr *> NonZero = analyzeNonZero(FD, Sites, Ctx);
    // A check wins over a sanitizer.
    for (auto [Site, Divisor, Index] : DivisorObligations)
      if (NonZero.contains(Site))
        Out.Obligations[Index].By = Mechanism::KnownNonZero;
    ParameterOrigins Origins(FD, &Pointers);
    if (!FD) {
      finishCalls(nullptr, nullptr, Origins);
      return;
    }

    Sites.clear();
    for (auto [Site, Pointer, Index] : LifetimeObligations)
      Sites.try_emplace(Site, Pointer);
    const LifetimeProofs &Proven = Lifetimes.findProven(*FD, Sites, Borrows);
    // A Borrow keeps what it borrows valid even behind the analysis' back.
    for (auto [Site, Pointer, Index] : LifetimeObligations)
      if (Proven.BorrowedDereferences.contains(Site))
        Out.Obligations[Index].By = Mechanism::WebKitBorrow;
      else if (Proven.Dereferences.contains(Site))
        Out.Obligations[Index].By = Mechanism::LifetimeSafety;
    for (const LifetimeProofs::Report &R : Proven.Reports)
      addReported(R);

    // What proves an obligation is preferred to trusting an annotation.
    for (size_t I = FirstObligation; I < Out.Obligations.size(); ++I)
      if (!trustsAnnotation(Out.Obligations[I].By))
        Out.Obligations[I].Trusts.reset();

    // A declaration seen after the definition says nothing of its body.
    bool Defines = FD->doesThisDeclarationHaveABody();
    if (Out.Definition && Defines)
      Out.Definition->LifetimeVouched = Proven.Vouches;
    exportObligations(*FD, Origins, FirstObligation);
    // What WebKit's checkers would decide matters only for what nothing
    // else decides, and is not the callers' (exported): the checkers accept
    // a parameter because they check its callers' arguments.
    for (auto [Site, Pointer, Index] : LifetimeObligations)
      if (Out.Obligations[Index].By == Mechanism::None)
        SaferCpp.decide(*FD, {Site, Pointer, CallOn.lookup(Site)},
                        Out.Obligations[Index]);
    finishCalls(FD, &Proven, Origins);
    if (Defines) {
      addAnnotations(*FD);
      addBoundary(*FD);
    }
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
        // Evaluated at compile time, where undefined behavior is an error.
        VD && (VD->isConstexpr() || VD->hasAttr<ConstInitAttr>())) {
      addVarInitializationConversions(VD);
      // Of an aggregate, and of the aggregates nested in it.
      if (const Expr *Init = VD->getInit())
        addListConversions(Init);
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
      bool Required =
          Fn ? requiresNonNullArgument(*Fn, D->getFunctionScopeIndex())
             : isNonNullPointer(D->getType());
      addStoreConversions(D->getDefaultArg(), D->getType(), Required,
                          /*MayTrap=*/false);
    }
    bool Result = ConstDynamicRecursiveASTVisitor::TraverseParmVarDecl(D);
    --EmittedElsewhere;
    return Result;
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
      addCallOperators(L->getLambdaClass());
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
    addRangeAccess(S);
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
  // A function named as a template argument of a function or class
  // template of the scored code is used where its specializations use the
  // parameter (`template <void (*F)(int *)> void call(int *p) { F(p); }`):
  // a call through the parameter is a direct call of it, and any other use
  // (storing it, passing it on) names it there, which those specializations
  // record. The code of system templates (or of templates without a
  // definition here) is not looked into: a function named as an argument of
  // one may be called where no call shows it. A type argument is looked
  // into whatever it is an argument of (`Outer<SysBox<&f>>`).
  bool TraverseTemplateArgumentLoc(const TemplateArgumentLoc &TAL) override {
    if (TAL.getArgument().getKind() == TemplateArgument::Type)
      return ConstDynamicRecursiveASTVisitor::TraverseTemplateArgumentLoc(TAL);
    if (ArgsOfScoredTemplate)
      return true;
    if (TAL.getArgument().getKind() == TemplateArgument::Expression)
      return findFunctionReferences(TAL.getSourceExpression());
    if (TAL.getArgument().getKind() == TemplateArgument::Declaration)
      if (const auto *Fn =
              dyn_cast<FunctionDecl>(TAL.getArgument().getAsDecl()))
        addAddressTaken(Fn);
    return true;
  }
  /// \returns whether the template arguments of a reference to \p D, a
  /// specialization of a function or class template, are those of a
  /// template of the scored code whose specializations are looked into: it
  /// is outside system headers, and \p D is defined here (not only
  /// instantiated elsewhere, `extern template`).
  bool isScoredTemplate(const Decl *D) const {
    const Decl *Template = nullptr;
    if (const auto *FD = dyn_cast_or_null<FunctionDecl>(D);
        FD && FD->isDefined())
      Template = FD->getPrimaryTemplate();
    else if (const auto *Spec =
                 dyn_cast_or_null<ClassTemplateSpecializationDecl>(D);
             Spec && Spec->hasDefinition() &&
             Spec->getTemplateSpecializationKind() !=
                 TSK_ExplicitInstantiationDeclaration)
      Template = Spec->getSpecializedTemplate();
    return Template && !System.isSystem(Template);
  }
  bool TraverseDeclRefExpr(const DeclRefExpr *E) override {
    llvm::SaveAndRestore Scored(ArgsOfScoredTemplate,
                                isScoredTemplate(E->getDecl()));
    return ConstDynamicRecursiveASTVisitor::TraverseDeclRefExpr(E);
  }
  bool TraverseMemberExpr(const MemberExpr *E) override {
    llvm::SaveAndRestore Scored(ArgsOfScoredTemplate,
                                isScoredTemplate(E->getMemberDecl()));
    return ConstDynamicRecursiveASTVisitor::TraverseMemberExpr(E);
  }
  bool TraverseTemplateSpecializationTypeLoc(TemplateSpecializationTypeLoc TL,
                                             bool TraverseQualifier) override {
    // Of an alias template, the arguments are not those of the class.
    const auto *Spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(
        TL.getTypePtr()->getAsCXXRecordDecl());
    const TemplateDecl *Named =
        TL.getTypePtr()->getTemplateName().getAsTemplateDecl();
    llvm::SaveAndRestore Scored(
        ArgsOfScoredTemplate,
        Spec && Named &&
            Spec->getSpecializedTemplate()->getCanonicalDecl() ==
                Named->getCanonicalDecl() &&
            isScoredTemplate(Spec));
    return ConstDynamicRecursiveASTVisitor::
        TraverseTemplateSpecializationTypeLoc(TL, TraverseQualifier);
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
  // Neither does code under a condition that is a constant (`if (verbose)`
  // with `static const bool verbose = false;`, `while (0)`): dead code is
  // not charged, unless a label in it may be jumped to.
  bool TraverseIfStmt(const IfStmt *S) override {
    if (S->isConsteval())
      return TraverseStmt(S->isNegatedConsteval() ? S->getThen()
                                                  : S->getElse());
    std::optional<const Stmt *> Taken = takenBranch(S);
    if (!Taken)
      return ConstDynamicRecursiveASTVisitor::TraverseIfStmt(S);
    return TraverseStmt(S->getInit()) &&
           (S->isConstexpr() || TraverseStmt(S->getCond())) &&
           TraverseStmt(*Taken);
  }

  /// \returns the branch of \p If that runs (null for a missing `else`) if
  /// only one may: of `if constexpr`, or under a condition that is a
  /// constant.
  std::optional<const Stmt *> takenBranch(const IfStmt *If) const {
    if (std::optional<const Stmt *> Taken = If->getNondiscardedCase(Ctx))
      return Taken;
    if (If->getConditionVariable())
      return std::nullopt;
    std::optional<bool> Value =
        getConstantCondition(If->getCond(), If->getElse(), If->getThen());
    if (!Value)
      return std::nullopt;
    return *Value ? If->getThen() : If->getElse();
  }
  bool TraverseConditionalOperator(const ConditionalOperator *E) override {
    if (std::optional<bool> Value = getConstantCondition(
            E->getCond(), E->getFalseExpr(), E->getTrueExpr()))
      return TraverseStmt(E->getCond()) &&
             TraverseStmt(*Value ? E->getTrueExpr() : E->getFalseExpr());
    return ConstDynamicRecursiveASTVisitor::TraverseConditionalOperator(E);
  }
  bool TraverseBinaryOperator(const BinaryOperator *E) override {
    // `false && x`, `true || x`.
    if (E->isLogicalOp()) {
      bool Or = E->getOpcode() == BO_LOr;
      if (std::optional<bool> Value =
              getConstantCondition(E->getLHS(), Or ? E->getRHS() : nullptr,
                                   Or ? nullptr : E->getRHS());
          Value && *Value == Or)
        return TraverseStmt(E->getLHS());
    }
    return ConstDynamicRecursiveASTVisitor::TraverseBinaryOperator(E);
  }
  bool TraverseWhileStmt(const WhileStmt *S) override {
    if (!S->getConditionVariable())
      if (std::optional<bool> Value =
              getConstantCondition(S->getCond(), nullptr, S->getBody());
          Value && !*Value)
        return TraverseStmt(S->getCond());
    return ConstDynamicRecursiveASTVisitor::TraverseWhileStmt(S);
  }
  bool TraverseForStmt(const ForStmt *S) override {
    if (!S->getConditionVariable())
      if (std::optional<bool> Value =
              getConstantCondition(S->getCond(), nullptr, S->getBody());
          Value && !*Value)
        return TraverseStmt(S->getInit()) && TraverseStmt(S->getCond());
    return ConstDynamicRecursiveASTVisitor::TraverseForStmt(S);
  }
  // What follows, in the same block, a statement that always jumps away
  // (`break;`, `return;`, or `if (!0) break;` under a constant condition,
  // as libpas' assertions expand to when disabled) is dead too, unless a
  // label in it may be jumped to.
  bool TraverseCompoundStmt(const CompoundStmt *S) override {
    if (!WalkUpFromCompoundStmt(S))
      return false;
    llvm::ArrayRef<const Stmt *> Body(S->body_begin(), S->size());
    for (auto [I, Child] : llvm::enumerate(Body)) {
      if (!TraverseStmt(Child))
        return false;
      if (alwaysJumps(Child) &&
          llvm::none_of(Body.drop_front(I + 1),
                        [](const Stmt *Rest) { return containsLabel(Rest); }))
        return true;
    }
    return true;
  }

  /// \returns whether the statement \p S never completes normally: it is a
  /// jump, `throw`, a call of a `noreturn` function (`abort()`,
  /// `__builtin_unreachable()`), an `if` whose condition is a constant (or
  /// that is `constexpr`) taking a branch that always jumps, or a block whose
  /// last statement does; seen through labels and cases (`case 1: return;`).
  bool alwaysJumps(const Stmt *S) const {
    while (true) {
      if (const auto *Attributed = dyn_cast_or_null<AttributedStmt>(S))
        S = Attributed->getSubStmt();
      else if (const auto *Label = dyn_cast_or_null<LabelStmt>(S))
        S = Label->getSubStmt();
      else if (const auto *Case = dyn_cast_or_null<SwitchCase>(S))
        S = Case->getSubStmt();
      else
        break;
    }
    if (const auto *E = dyn_cast_or_null<Expr>(S))
      S = E->IgnoreImplicit();
    if (isa_and_nonnull<BreakStmt, ContinueStmt, ReturnStmt, GotoStmt,
                        IndirectGotoStmt, CXXThrowExpr>(S))
      return true;
    if (const auto *Call = dyn_cast_or_null<CallExpr>(S)) {
      const FunctionDecl *Callee = Call->getDirectCallee();
      return Callee && Callee->isNoReturn();
    }
    if (const auto *Block = dyn_cast_or_null<CompoundStmt>(S))
      return !Block->body_empty() && alwaysJumps(Block->body_back());
    const auto *If = dyn_cast_or_null<IfStmt>(S);
    if (!If || If->isConsteval())
      return false;
    std::optional<const Stmt *> Taken = takenBranch(If);
    return Taken && alwaysJumps(*Taken);
  }

  bool VisitUnaryOperator(const UnaryOperator *UO) override {
    const Expr *Sub = UO->getSubExpr();
    SourceLocation Loc = UO->getOperatorLoc();
    switch (UO->getOpcode()) {
    case UO_Deref:
      if (Sub->getType()->isObjectPointerType() && !isArray(Sub) &&
          !isThis(Sub))
        addDereference(UO, Sub, Loc, trappedBy(SanitizerKind::Null, Loc));
      break;
    case UO_PreInc:
    case UO_PreDec:
    case UO_PostInc:
    case UO_PostDec: {
      QualType T = Sub->getType();
      if (T->isObjectPointerType()) {
        addBounds(Loc, Mechanism::None, Sub);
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
    if (BO->getOpcode() == BO_Assign) {
      noteUnionWrite(LHS);
      StoreTarget Target = classifyStorage(LHS);
      if (Target != StoreTarget::Own && !storesOffsetOf(LHS, RHS))
        addEscapes(RHS, LHS->isTypeDependent() ? QualType() : LHS->getType(),
                   BO->getOperatorLoc(), Target == StoreTarget::This);
      // Code generation checks a built-in assignment to a pointer declared
      // non-null, unless Objective-C ownership manages it.
      addStoreConversions(RHS, LHS->getType(), isNonNullPointer(LHS->getType()),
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
        addBounds(Loc, arithmeticStaysInArray(BO), offsetPointer(BO));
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
        if ((!Divisor || Divisor->isZero()) &&
            add(ObligationCategory::DivByZero, Loc,
                trappedBy(SanitizerKind::IntegerDivideByZero, Loc)
                    ? Mechanism::Sanitizer
                    : Mechanism::None) &&
            !Divisor)
          DivisorObligations.push_back({BO, RHS, Out.Obligations.size() - 1});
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
          Ctx.getLangOpts().CPlusPlus && MPT && MPT->isMemberDataPointer() &&
          Object->isUnionType())
        addUnionAccess(BO, Loc);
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
    // The bounds sanitizer checks indexing into an array of known size, but
    // not into one that may be a flexible array member.
    if (Bounds == Mechanism::None && arrayTypeOf(Base) &&
        !Base->IgnoreParenImpCasts()->isFlexibleArrayMemberLike(
            Ctx, Ctx.getLangOpts().getStrictFlexArraysLevel()) &&
        trappedBy(SanitizerKind::ArrayBounds, Loc))
      Bounds = Mechanism::Sanitizer;
    addBounds(Loc, Bounds, Base);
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
    if (const auto *Field = dyn_cast<FieldDecl>(Member);
        Field && Field->getParent()->isUnion() && Ctx.getLangOpts().CPlusPlus)
      addUnionAccess(E, E->getMemberLoc());
    if (!E->isArrow())
      return true;
    if ((IsField || (Method && Method->isInstance())) &&
        Base->getType()->isObjectPointerType() && !isArray(Base) &&
        !isThis(Base) && !isChargedArrow(Base)) {
      SourceLocation Loc = E->getOperatorLoc();
      addDereference(E, Base, Loc, trappedBy(SanitizerKind::Null, Loc));
    }
    return true;
  }

  // `p->ivar` dereferences the Objective-C object pointer p, but `self`.
  bool VisitObjCIvarRefExpr(const ObjCIvarRefExpr *E) override {
    if (E->isArrow() && !isSelf(E->getBase()))
      addDereference(E, E->getBase(), E->getOpLoc(), /*Trapped=*/false);
    return true;
  }

  // A message uses its receiver (but `self`, `super` or a class, and what
  // `alloc` just allocated): messaging nil does nothing. The method it
  // calls is not known (methods are not scored), as that of an indirect
  // call. (A property access is a message whose receiver is bound to an
  // opaque value.)
  bool VisitObjCMessageExpr(const ObjCMessageExpr *E) override {
    auto Bound = [](const Expr *Arg) {
      const auto *OVE = dyn_cast<OpaqueValueExpr>(Arg->IgnoreParenImpCasts());
      return OVE && OVE->getSourceExpr() ? OVE->getSourceExpr() : Arg;
    };
    if (const Expr *Receiver = E->getInstanceReceiver()) {
      Receiver = Bound(Receiver);
      const auto *Allocation =
          dyn_cast<ObjCMessageExpr>(Receiver->IgnoreParenImpCasts());
      if (!isSelf(Receiver) &&
          !(Allocation && Allocation->getMethodFamily() == OMF_alloc))
        addLifetime(E, Receiver, E->getExprLoc());
    }
    PendingCall Pending;
    Pending.Call = E;
    Pending.Unknown = true;
    const ObjCMethodDecl *Method = E->getMethodDecl();
    for (auto [I, Arg] : llvm::enumerate(E->arguments()))
      Pending.Args.push_back({Bound(Arg), static_cast<unsigned>(I),
                              Method && I < Method->param_size()
                                  ? Method->parameters()[I]->getType()
                                  : Arg->getType()});
    if (passesUnknown(Pending))
      addCallSite(CallKind::Message, nullptr, E->getExprLoc(),
                  std::move(Pending));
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
    const FunctionDecl *Direct = Call->getDirectCallee();
    addCallEscapes(Call);
    // A trivial assignment of a union member of class type stores to it, as
    // a built-in assignment does.
    if (Op && Op->getOperator() == OO_Equal && Op->getNumArgs() == 2)
      if (const auto *MD = dyn_cast_or_null<CXXMethodDecl>(Direct);
          MD && MD->isTrivial())
        noteUnionWrite(Op->getArg(0));
    addLibraryCast(Call, Loc);
    bool AddedBounds = addLibraryPrecondition(Call, Loc);
    // The views of the library are not scored: accessing an element through
    // one is charged here (a view of the scored code exports what its
    // accessors dereference, see isViewAccessor).
    if (Direct && System.isSystem(Direct))
      if (const Expr *View = getAccessedView(Call))
        addViewAccess(Call, View, Loc);
    if (!AddedBounds)
      addSafeBuffersObligation(Call, Loc);
    // The callee is named to be called, not to take its address.
    CalleeReferences.insert(getCalleeReference(Call->getCallee()));
    if (Op && Op->getOperator() == OO_Call && Op->getNumArgs())
      if (const auto *L = dyn_cast<LambdaExpr>(Op->getArg(0)
                                                   ->IgnoreImplicit()
                                                   ->IgnoreParens()
                                                   ->IgnoreImplicit()))
        CalledAtOnce.insert(L);
    addCall(Call, Loc);
    return true;
  }

  bool VisitCXXConstructExpr(const CXXConstructExpr *Construct) override {
    addArgumentConversions(Construct);
    // What an aliasing smart pointer points to escapes wherever it is: its
    // copies keep the owner alive, not it.
    if (!Construct->isInstantiationDependent() &&
        isAliasingConstruction(Construct))
      addEscapes(Construct->getArg(1), QualType(),
                 Construct->getArg(1)->getExprLoc());
    // A thread runs what it is given once its constructor returns.
    if (const CXXConstructorDecl *Ctor = Construct->getConstructor();
        Ctor && System.isSystem(Ctor) &&
        llvm::is_contained({"thread", "jthread"},
                           getStdClassName(Ctor->getParent())) &&
        !Construct->isInstantiationDependent() &&
        !Ctor->isCopyOrMoveConstructor())
      for (const Expr *Arg : Construct->arguments())
        addEscapes(Arg, QualType(), Arg->getExprLoc());
    bool AddedBounds =
        addLibraryPrecondition(Construct, Construct->getExprLoc());
    if (!AddedBounds)
      addSafeBuffersObligation(Construct, Construct->getExprLoc());
    addConstruction(Construct);
    return true;
  }

  bool VisitDeclRefExpr(const DeclRefExpr *E) override {
    noteFunctionReference(E);
    return true;
  }

  bool VisitCastExpr(const CastExpr *CE) override {
    if (CE->getCastKind() == CK_FloatingToIntegral)
      addConversion(CE->getExprLoc());
    if (CE->getCastKind() == CK_LValueToRValue)
      addUnionRead(CE);
    if (Ctx.getLangOpts().ObjCAutoRefCount)
      addUnretainedUse(CE);
    // In C, a `void *` converts to any object pointer implicitly, as
    // `static_cast` converts it in C++.
    if (isa<ImplicitCastExpr>(CE) && !ExplicitCastSteps.contains(CE) &&
        CE->getCastKind() == CK_BitCast &&
        isUncheckedCastKind(CE, Ctx, RelaxedAliasing))
      addCast(CE);
    return true;
  }

  bool VisitExplicitCastExpr(const ExplicitCastExpr *CE) override {
    const Expr *Written = CE->getSubExprAsWritten();
    // Removing qualifiers from a pointer only for this cast to add them back
    // (`reinterpret_cast<const U *>(const_cast<T *>(p))`) or to convert it to
    // an integer (`reinterpret_cast<uintptr_t>(const_cast<T *>(p))`) assumes
    // nothing, as converting `p` itself would not (visited before the
    // operand). Discarding it (`(void)`) is not converting it, nor is
    // constructing an object from it (`S(const_cast<T *>(p))`), which may
    // keep the pointer.
    if (const auto *Inner = dyn_cast<ExplicitCastExpr>(Written->IgnoreParens());
        Inner &&
        (CE->getTypeAsWritten()->isScalarType() ||
         CE->getTypeAsWritten()->isReferenceType()) &&
        !castsAwayQualifiers(Inner->getSubExprAsWritten(),
                             CE->getTypeAsWritten(), Ctx))
      Requalified.insert(Inner);
    // An explicit cast may be represented as a chain of implicit casts below
    // the one that is written, e.g. a C-style cast that also removes const.
    bool Unchecked = !Requalified.contains(CE) && castsAwayQualifiers(CE, Ctx);
    for (const Expr *E = CE; E != Written;) {
      const auto *Step = dyn_cast<CastExpr>(E);
      if (!Step)
        break;
      ExplicitCastSteps.insert(Step);
      Unchecked = Unchecked || isUncheckedCastKind(Step, Ctx, RelaxedAliasing);
      E = Step->getSubExpr();
    }
    if (Unchecked)
      addCast(CE);
    // No sanitizer checks a cast to a pointer declared non-null.
    addStoreConversions(Written, CE->getTypeAsWritten(),
                        isNonNullPointer(CE->getType()),
                        /*MayTrap=*/false, CE->getExprLoc());
    return true;
  }

  bool VisitCXXNewExpr(const CXXNewExpr *E) override {
    addNewEscapes(E);
    // A pointer declared non-null allocated with a value converts it; what a
    // braced list initializes is charged where it is.
    QualType Allocated = E->getAllocatedType();
    const Expr *Init = E->getInitializer();
    if (const auto *PLE = dyn_cast_or_null<ParenListExpr>(Init);
        PLE && PLE->getNumExprs() == 1)
      Init = PLE->getExpr(0);
    if (!E->isArray() && isNonNullPointer(Allocated) && Init &&
        !isa<ImplicitValueInitExpr, InitListExpr, ParenListExpr>(Init))
      addStoreConversions(Init, Allocated, /*Required=*/true,
                          /*MayTrap=*/false);
    return true;
  }

  bool VisitVarDecl(const VarDecl *VD) override {
    addVarInitializationConversions(VD);
    // A variable of static or thread storage duration outlives the function.
    // What a constant initializer stores (its constructors among it) only
    // points to static storage.
    if (VD->hasGlobalStorage() && !isa<ParmVarDecl>(VD) && VD->getInit() &&
        VD->isThisDeclarationADefinition() != VarDecl::DeclarationOnly) {
      bool Constant = !VD->getType()->isDependentType() &&
                      !VD->getInit()->isValueDependent() &&
                      VD->hasConstantInitialization();
      if (!Constant)
        noteNotOwnConstructions(VD->getInit(),
                                VD->getTLSKind() == VarDecl::TLS_None);
      addEscapes(VD->getInit(), VD->getType(), VD->getLocation(),
                 /*IntoThis=*/false, Constant);
    }
    return true;
  }

  // An exception object outlives the function that throws it.
  bool VisitCXXThrowExpr(const CXXThrowExpr *E) override {
    if (const Expr *Sub = E->getSubExpr()) {
      noteNotOwnConstructions(Sub);
      addEscapes(Sub, QualType(), E->getThrowLoc());
    }
    return true;
  }

  // A default member initializer is charged to the class.
  bool VisitFieldDecl(const FieldDecl *FD) override {
    if (const Expr *Init = FD->getInClassInitializer())
      addStoreConversions(Init, FD->getType(),
                          isNonNullPointer(FD->getType().getNonReferenceType()),
                          /*MayTrap=*/false);
    return true;
  }

  bool VisitReturnStmt(const ReturnStmt *RS) override {
    const Expr *Value = RS->getRetValue();
    if (!Value || !ReturnContext)
      return true;
    addReturnedClosureEscape(Value);
    if (const auto *FD = dyn_cast<FunctionDecl>(ReturnContext)) {
      SourceLocation Loc = Value->getExprLoc();
      if (requiresNonNullReturn(*FD))
        addNullConversion(Value, Loc, returnTraps(*FD, Loc));
      return true;
    }
    // The return type of a block, when it is written.
    const auto *BD = cast<BlockDecl>(ReturnContext);
    const TypeSourceInfo *Signature = BD->getSignatureAsWritten();
    const auto *FT =
        Signature ? Signature->getType()->getAs<FunctionType>() : nullptr;
    if (FT)
      addStoreConversions(
          Value, FT->getReturnType(),
          isNonNullPointer(FT->getReturnType().getNonReferenceType()),
          /*MayTrap=*/false);
    return true;
  }

  bool TraverseInitListExpr(const InitListExpr *E) override {
    return traverseSemanticForm(*this, E);
  }
  bool VisitInitListExpr(const InitListExpr *E) override {
    addAggregateConversions(E);
    return true;
  }
  bool VisitCXXParenListInitExpr(const CXXParenListInitExpr *E) override {
    if (AggregateInits.insert(E).second)
      addAggregateConversions(E->getType(), E->getInitExprs(),
                              E->getInitializedFieldInUnion());
    return true;
  }

private:
  /// \returns the value of the condition \p Cond if it folds to a constant,
  /// as `if (0)` or a `static const bool` initialized to a constant does;
  /// none if it is dependent, or if what the value skips (\p SkippedIfTrue
  /// or \p SkippedIfFalse) contains a label, which a jump may reach.
  std::optional<bool> getConstantCondition(const Expr *Cond,
                                           const Stmt *SkippedIfTrue,
                                           const Stmt *SkippedIfFalse) const {
    bool Value;
    if (!Cond || Cond->isValueDependent() ||
        !Cond->EvaluateAsBooleanCondition(Value, Ctx) ||
        containsLabel(Value ? SkippedIfTrue : SkippedIfFalse))
      return std::nullopt;
    return Value;
  }

  void addCast(const CastExpr *CE) {
    const auto *Explicit = dyn_cast<ExplicitCastExpr>(CE);
    const Expr *Operand =
        Explicit ? Explicit->getSubExprAsWritten() : CE->getSubExpr();
    if (isSpelledInSystem(CE, Operand))
      return;
    addCast(Operand, CE->isGLValue(), CE->getExprLoc(), isDowncast(CE));
  }

  /// \returns whether a system macro spells the cast \p CE and what it
  /// converts, \p Operand, but literals (`CFSTR("abc")`): it is the system's
  /// code, wherever it is expanded. An operand the macro is given
  /// (`SYS_CAST(p)`), even in part (`SYS_CAST(f(p))`), is the user's, and
  /// so is a number it converts itself (`SYS_CAST(0x1000)`).
  bool isSpelledInSystem(const CastExpr *CE, const Expr *Operand) const {
    SourceLocation Spelled[] = {CE->getExprLoc(), CE->getBeginLoc(),
                                CE->getEndLoc()};
    if (!CE->getExprLoc().isMacroID() ||
        !llvm::all_of(Spelled, [&](SourceLocation L) {
          return System.isSpelledInSystem(L);
        }))
      return false;
    const Expr *Converted = Operand->IgnoreParenImpCasts();
    llvm::SmallVector<const Stmt *, 8> Worklist{Operand};
    while (!Worklist.empty()) {
      const Stmt *S = Worklist.pop_back_val();
      if (!S)
        continue;
      if (const auto *E = dyn_cast<Expr>(S);
          E &&
          isa<StringLiteral, IntegerLiteral, CharacterLiteral, FloatingLiteral,
              CXXBoolLiteralExpr>(E->IgnoreImpCasts()) &&
          (isa<StringLiteral>(Converted) ||
           E->IgnoreParenImpCasts() != Converted))
        continue;
      if (!System.isSpelledInSystem(S->getBeginLoc()) ||
          !System.isSpelledInSystem(S->getEndLoc()))
        return false;
      llvm::append_range(Worklist, S->children());
    }
    return true;
  }

  /// Adds a Cast obligation at \p Loc of converting \p Operand: the object it
  /// designates if \p Object, else its value. Only a downcast of `this`
  /// itself (\p Downcast, isDowncast, of what is exactly `this`) is exported
  /// for `this`.
  void addCast(const Expr *Operand, bool Object, SourceLocation Loc,
               bool Downcast = false) {
    if (add(ObligationCategory::Cast, Loc))
      CastObligations.push_back(
          {Operand, Object, Downcast, Out.Obligations.size() - 1});
  }

  /// Adds the Cast obligation of the call \p Call at \p Loc of a library
  /// function that converts as an unchecked cast would
  /// (getLibraryCastOperand).
  void addLibraryCast(const CallExpr *Call, SourceLocation Loc) {
    const FunctionDecl *FD = Call->getDirectCallee();
    if (!FD)
      return;
    if (const Expr *Operand = getLibraryCastOperand(
            *Call, *FD, System.isSystem(FD), Ctx, RelaxedAliasing))
      addCast(Operand, /*Object=*/false, Loc);
  }

  /// Adds the Null obligation of converting the value of \p Source to a
  /// pointer declared non-null at \p Loc, unless \p Source is declared
  /// non-null too. \p Trapped is whether a sanitizer stops the program if
  /// it is null.
  void addNullConversion(const Expr *Source, SourceLocation Loc, bool Trapped) {
    if (Source->isInstantiationDependent() || isDeclaredNonNull(Source))
      return;
    if (!add(ObligationCategory::Null, Loc,
             Trapped ? Mechanism::Sanitizer : Mechanism::None))
      return;
    // As it appears in the CFG.
    const Expr *Value = ignoreParensAndFullExprs(Source);
    NullObligations.push_back({Value, Value, Out.Obligations.size() - 1});
  }

  /// Adds the Null obligation of storing the value of \p Source where a
  /// value of type \p Target is expected (initializing, assigning, casting)
  /// if \p Required (the target is declared non-null), which the
  /// nullability-assign sanitizer traps if \p MayTrap (code generation
  /// checks this store). \p Loc defaults to the location of \p Source.
  void addStoreConversions(const Expr *Source, QualType Target, bool Required,
                           bool MayTrap,
                           SourceLocation Loc = SourceLocation()) {
    if (!Required || Target.isNull() || Target->isDependentType())
      return;
    // A scalar is initialized by the element of a braced list, or
    // value-initialized (null) by an empty one.
    if (const auto *ILE = dyn_cast<InitListExpr>(Source->IgnoreParens());
        ILE && ILE->getNumInits() == 1 && Target->isScalarType())
      Source = ILE->getInit(0);
    if (Loc.isInvalid())
      Loc = Source->getExprLoc();
    addNullConversion(Source, Loc,
                      MayTrap && !isa<ImplicitValueInitExpr>(Source) &&
                          trappedBy(SanitizerKind::NullabilityAssign, Loc));
  }

  /// Adds the Null obligation of converting the initializer of the variable
  /// \p VD, if it is declared non-null.
  void addVarInitializationConversions(const VarDecl *VD) {
    if (isa<ParmVarDecl, ImplicitParamDecl>(VD) || VD->isInvalidDecl() ||
        VD->getType()->isDependentType() || !VD->getInit())
      return;
    // Code generation checks the initialization of automatic variables
    // (not the binding of a reference, nor that of a __weak one, which ARC
    // initializes its own way); it emits that of the others as constants
    // where it can.
    QualType T = VD->getType();
    addStoreConversions(
        VD->getInit(), T, isNonNullPointer(T.getNonReferenceType()),
        VD->hasLocalStorage() && !VD->isConstexpr() && !T->isReferenceType() &&
            T.getObjCLifetime() != Qualifiers::OCL_Weak);
  }

  /// Adds the Escape obligations of the coroutine \p FD keeping its
  /// parameters in its frame: one for each that holds pointers
  /// (PointerHolders), at the parameter, exported to the calls as an escape
  /// of what they pass would be; and one for `this`, if it has one, charged
  /// in its body as storing `this` is. One holding pointers only an owner
  /// class owns is discharged by it (addOwnedEscape).
  void addCoroutineEscapes(const FunctionDecl &FD) {
    for (const ParmVarDecl *P : FD.parameters()) {
      QualType T = P->getType();
      if (!Holders.holdsEscaping(T)) {
        if (Holders.holds(T))
          addOwnedEscape(P->getLocation(), Holders.findOwner(T));
        continue;
      }
      ValueLevel Level = T->isReferenceType()       ? ValueLevel::Object
                         : T->isObjectPointerType() ? ValueLevel::Pointer
                                                    : ValueLevel::Inner;
      if (add(ObligationCategory::Escape, P->getLocation()))
        ParamEscapes.push_back(
            {Out.Obligations.size() - 1, P->getFunctionScopeIndex(), Level});
    }
    if (const auto *MD = dyn_cast<CXXMethodDecl>(&FD);
        MD && MD->isImplicitObjectMemberFunction())
      add(ObligationCategory::Escape, FD.getLocation());
  }

  /// Adds an Escape obligation if the function may return \p Value, a
  /// lambda (possibly converted, to a `std::function` say) capturing by
  /// reference a variable of automatic storage duration that is not a
  /// reference (or binding an init-capture by reference to storage of the
  /// contributor's own): the variable ends when the function returns, so the
  /// closure dangles whoever calls it, as a struct returned holding the
  /// address of a local does (the use of a capture in the closure's body is
  /// no dereference). Only what is returned is looked at, and the
  /// initializer of a local variable returned, not what is assigned to it.
  /// Returning is not an escape otherwise (UnsafetyScoreModel.md, Escapes).
  void addReturnedClosureEscape(const Expr *Value) {
    const Expr *E = Value;
    bool Followed = false;
    while (true) {
      E = E->IgnoreImplicit()->IgnoreParens();
      if (const auto *Construct = dyn_cast<CXXConstructExpr>(E);
          Construct && Construct->getNumArgs() == 1) {
        E = Construct->getArg(0);
      } else if (const auto *Cast = dyn_cast<CastExpr>(E)) {
        E = Cast->getSubExpr();
      } else if (const auto *DRE = dyn_cast<DeclRefExpr>(E); DRE && !Followed) {
        // A local variable returned: its initializer.
        const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
        if (!VD || !VD->isLocalVarDecl() || VD->getType()->isReferenceType() ||
            !VD->getInit())
          break;
        E = VD->getInit();
        Followed = true;
      } else {
        break;
      }
    }
    const auto *L = dyn_cast<LambdaExpr>(E);
    if (!L || L->isInstantiationDependent())
      return;
    for (const LambdaCapture &C : L->captures()) {
      if (!C.capturesVariable())
        continue;
      const auto *VD = dyn_cast<VarDecl>(C.getCapturedVar());
      if (!VD)
        continue;
      bool Dangles =
          VD->isInitCapture()
              ? VD->getType()->isReferenceType() && VD->getInit() &&
                    classifyStorage(VD->getInit()) == StoreTarget::Own
              : C.getCaptureKind() == LCK_ByRef && VD->hasLocalStorage() &&
                    !VD->getType()->isReferenceType();
      if (Dangles) {
        add(ObligationCategory::Escape,
            C.isImplicit() ? L->getCaptureDefaultLoc() : C.getLocation());
        return;
      }
    }
  }

  /// Adds the Null obligations of passing the arguments of the call or
  /// construction \p Call to the parameters declared non-null by a
  /// declaration of the callee (or by the type of the callee of an indirect
  /// call). Objective-C message sends, whose methods do not trust their
  /// parameters (see isDeclaredNonNull), are not charged.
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
          addStoreConversions(Arg, T, isNonNullPointer(T),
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
    lifetimes::FunctionCallInfo Info(Call);
    for (auto [I, Arg] : llvm::enumerate(Info.Args)) {
      // A default argument is converted where it is written.
      if (isa<CXXDefaultArgExpr>(Arg))
        continue;
      const ParmVarDecl *Param = lifetimes::getParamForArg(*Callee, I);
      if (!Param)
        continue;
      SourceLocation Loc = Arg->getExprLoc();
      if (requiresNonNullArgument(*Callee, Param->getFunctionScopeIndex()))
        addNullConversion(Arg, Loc,
                          MayTrap && trapsOnNullArgument(Callee, Param, Loc));
    }
  }

  /// Adds the Null obligations of how the user-provided constructor \p Ctor
  /// initializes the pointers declared non-null among the members of its
  /// class: those its initializers convert. Arrays are charged where their
  /// braced list is.
  void addFieldInitializationConversions(const CXXConstructorDecl &Ctor) {
    if (Ctor.isDelegatingConstructor() || !Ctor.isUserProvided())
      return;
    for (const CXXCtorInitializer *Init : Ctor.inits()) {
      const FieldDecl *F = Init->getAnyMember();
      if (!F || !Init->getInit() ||
          !isNonNullPointer(F->getType().getNonReferenceType()) ||
          isa<CXXDefaultInitExpr>(Init->getInit()))
        continue;
      // A constant evaluation of a constexpr constructor checks nothing; a
      // reference is bound unchecked.
      addStoreConversions(Init->getInit(), F->getType(), /*Required=*/true,
                          /*MayTrap=*/!Ctor.isConstexpr() &&
                              !F->getType()->isReferenceType());
    }
  }

  /// Adds the Null obligations of the braced list \p ILE (in semantic form):
  /// of the elements it converts to members (or elements) declared non-null,
  /// unless done already.
  void addAggregateConversions(const InitListExpr *ILE) {
    if (ILE->isTransparent() || !AggregateInits.insert(ILE).second)
      return;
    addAggregateConversions(ILE->getType(), ILE->inits(),
                            ILE->getInitializedFieldInUnion());
  }

  /// Calls \p Element with each of \p Inits, the elements initializing an
  /// aggregate of type \p T (bases first; \p UnionField is the member of a
  /// union initialized), and the type of what it initializes (\p T itself
  /// for a scalar, `int *p{q}`). A list that an error left incomplete may
  /// have no expression for an element; one initializing a range of them
  /// (`[0 ... 9] = E`) is given once.
  void forEachElement(
      QualType T, llvm::ArrayRef<const Expr *> Inits,
      const FieldDecl *UnionField,
      llvm::function_ref<void(const Expr *, QualType)> Element) const {
    llvm::SmallPtrSet<const Expr *, 8> Seen;
    auto Visit = [&](size_t I, QualType Target) {
      if (I < Inits.size() && Inits[I] && Seen.insert(Inits[I]).second)
        Element(Inits[I], Target);
    };
    if (const ArrayType *AT = Ctx.getAsArrayType(T)) {
      for (size_t I = 0; I < Inits.size(); ++I)
        Visit(I, AT->getElementType());
      return;
    }
    const RecordDecl *RD = T->getAsRecordDecl();
    if (!RD) {
      for (size_t I = 0; I < Inits.size(); ++I)
        Visit(I, T);
      return;
    }
    if (RD->isUnion()) {
      if (UnionField)
        Visit(0, UnionField->getType());
      return;
    }
    size_t I = 0;
    if (const auto *CRD = dyn_cast<CXXRecordDecl>(RD))
      for (const CXXBaseSpecifier &B : CRD->bases())
        Visit(I++, B.getType());
    for (const FieldDecl *F : RD->fields())
      if (!F->isUnnamedBitField())
        Visit(I++, F->getType());
  }

  /// Likewise for the aggregate of type \p T initialized by \p Inits (see
  /// forEachElement). What is value-initialized converts nothing.
  void addAggregateConversions(QualType T, llvm::ArrayRef<const Expr *> Inits,
                               const FieldDecl *UnionField) {
    if (T->isDependentType() || !(T->isArrayType() || T->isRecordType()))
      return;
    forEachElement(
        T, Inits, UnionField, [&](const Expr *Init, QualType Target) {
          if (addListConversions(Init))
            return;
          if (!isa<ImplicitValueInitExpr, CXXConstructExpr, CXXDefaultInitExpr>(
                  Init))
            addStoreConversions(Init, Target,
                                isNonNullPointer(Target.getNonReferenceType()),
                                /*MayTrap=*/false);
        });
  }

  /// Adds the Null obligations of the elements of \p E if it is a list
  /// initializing an aggregate (`{..}`, `(..)`), also given as a functional
  /// cast (`S{..}`, `S(..)`), and of the lists nested in it: those of a
  /// constant initializer are not visited otherwise.
  /// \returns whether \p E is such a list.
  bool addListConversions(const Expr *E) {
    E = E->IgnoreParenImpCasts();
    if (const auto *Cast = dyn_cast<CXXFunctionalCastExpr>(E))
      E = Cast->getSubExpr()->IgnoreParenImpCasts();
    if (const auto *ILE = dyn_cast<InitListExpr>(E)) {
      if (const InitListExpr *Semantic =
              ILE->isSemanticForm() ? ILE : ILE->getSemanticForm())
        addAggregateConversions(Semantic);
      return true;
    }
    if (const auto *PLE = dyn_cast<CXXParenListInitExpr>(E)) {
      VisitCXXParenListInitExpr(PLE);
      return true;
    }
    return false;
  }

  /// \returns whether returning null at \p Loc from \p FD stops the program:
  /// it is declared to return non-null, and the sanitizer checking that
  /// traps. A constant evaluation of a constexpr function checks nothing, and
  /// may initialize what is used at run time.
  bool returnTraps(const FunctionDecl &FD, SourceLocation Loc) const {
    if (!FD.getReturnType()->isPointerType() ||
        isa_and_nonnull<CoroutineBodyStmt>(FD.getBody()) || FD.isConstexpr())
      return false;
    return (FD.hasAttr<ReturnsNonNullAttr>() &&
            trappedBy(SanitizerKind::ReturnsNonnullAttribute, Loc)) ||
           (isNonNullPointer(FD.getReturnType()) &&
            trappedBy(SanitizerKind::NullabilityReturn, Loc));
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
        // A smart pointer field of an owner class is trusted as a raw
        // pointer field is (Mechanism::OwnerInvariant): the library's
        // checks, and null checks, are preferred. The smart pointer is the
        // first argument of `*u`, or the object of `u.operator*()`.
        const Expr *Object = nullptr;
        if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(E);
            Op && Op->getNumArgs() >= 1)
          Object = Op->getArg(0);
        else if (const auto *MCE = dyn_cast<CXXMemberCallExpr>(E))
          Object = MCE->getImplicitObjectArgument();
        bool Owned = By == Mechanism::None &&
                     Pre.Category == ObligationCategory::Null && Object &&
                     OwnerKeepsNonNull && isOwnedSmartPointer(Object);
        if (Owned)
          By = Mechanism::OwnerInvariant;
        // A null check of a smart pointer discharges the Null obligation of
        // its dereference, as one of a raw pointer does.
        if (add(Pre.Category, Loc, By) &&
            Pre.Category == ObligationCategory::Null && Object) {
          if (Owned)
            Out.Obligations.back().Trusts = OwnerId;
          NullObligations.push_back({E, Object, Out.Obligations.size() - 1});
        }
        continue;
      }
      addBounds(Loc, By);
      AddedBounds = true;
    }
    return AddedBounds;
  }

  /// Adds the Bounds obligation of \p E at \p Loc if the Safe Buffers model
  /// considers it unsafe and nothing else charges it, e.g. a call to
  /// `memcpy`. Raw pointer arithmetic and the standard library operations
  /// charged above are not charged again, nor is the call of a function of
  /// the scored code annotated `[[clang::unsafe_buffer_usage]]`, which is
  /// scored as any function (what it exports is charged at the call): the
  /// annotation must not cost more than its absence. One of system code is,
  /// as its body is not scored.
  /// \returns whether it added it.
  bool addSafeBuffersObligation(const Expr *E, SourceLocation Loc) {
    const FunctionDecl *Callee = nullptr;
    if (const auto *Call = dyn_cast<CallExpr>(E))
      Callee = Call->getDirectCallee();
    else if (const auto *Construct = dyn_cast<CXXConstructExpr>(E))
      Callee = Construct->getConstructor();
    if (Callee && Callee->hasAttr<UnsafeBufferUsageAttr>() &&
        !System.isSystem(Callee))
      return false;
    return SafeBuffers.reports(E) && add(ObligationCategory::Bounds, Loc);
  }

  /// Adds the Union obligation of \p E, an access to a member of a union (a
  /// member access, or `.*` or `->*`) at \p Loc, unless it is stored to.
  /// Everything else counts as reading it, including taking its address,
  /// binding a reference to it, calling its member functions and
  /// constructing an object in its storage: what is done with it is not
  /// followed.
  void addUnionAccess(const Expr *E, SourceLocation Loc) {
    if (!UnionWrites.contains(E) && add(ObligationCategory::Union, Loc))
      UnionObligations.push_back({E, Out.Obligations.size() - 1});
  }

  /// Notes that the glvalue \p E is stored to by a built-in or trivial
  /// assignment: the union members it is, or is part of, are not read.
  void noteUnionWrite(const Expr *E) {
    forEachUnionAccess(E, [&](const Expr *Member, SourceLocation) {
      UnionWrites.insert(Member);
      return true;
    });
  }

  /// In C, adds the Union obligation of the load \p Load if it reads a member
  /// of a union, or a part of one: where reading another member than the
  /// last one stored reinterprets its bytes (C11 6.5.2.3p3), only a value
  /// that may have a trap representation counts.
  void addUnionRead(const CastExpr *Load) {
    if (Ctx.getLangOpts().CPlusPlus ||
        !mayHaveTrapRepresentation(Load->getType(), Ctx, /*Enums=*/false))
      return;
    forEachUnionAccess(Load->getSubExpr(),
                       [&](const Expr *Member, SourceLocation Loc) {
                         addUnionAccess(Member, Loc);
                         return false;
                       });
  }

  /// Calls \p Visit with each access to a member of a union (a member access,
  /// or `.*` or `->*`) and its location that the glvalue \p E is, or is a part
  /// of through `.` and array indexing (`u.i`, `p->s.a`, `u.*m`), innermost
  /// first, while it returns true.
  static void forEachUnionAccess(
      const Expr *E,
      llvm::function_ref<bool(const Expr *, SourceLocation)> Visit) {
    while (true) {
      E = ignoreParenNoOpCasts(E);
      const Expr *Member = nullptr;
      SourceLocation Loc;
      const Expr *Base = nullptr;
      bool IsArrow = false;
      if (const auto *ME = dyn_cast<MemberExpr>(E)) {
        if (const auto *F = dyn_cast<FieldDecl>(ME->getMemberDecl());
            F && F->getParent()->isUnion())
          std::tie(Member, Loc) = std::pair(ME, ME->getMemberLoc());
        Base = ME->getBase();
        IsArrow = ME->isArrow();
      } else if (const auto *BO = dyn_cast<BinaryOperator>(E);
                 BO && BO->isPtrMemOp()) {
        QualType Object = BO->getOpcode() == BO_PtrMemI
                              ? BO->getLHS()->getType()->getPointeeType()
                              : BO->getLHS()->getType();
        if (Object->isUnionType())
          std::tie(Member, Loc) = std::pair(BO, BO->getOperatorLoc());
        Base = BO->getLHS();
        IsArrow = BO->getOpcode() == BO_PtrMemI;
      } else if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E);
                 ASE && isArray(ASE->getBase())) {
        E = ASE->getBase()->IgnoreParenImpCasts();
        continue;
      }
      if (Member && !Visit(Member, Loc))
        return;
      if (!Base || IsArrow)
        return;
      E = Base;
    }
  }

  /// Adds a Bounds obligation at \p Loc, decided by \p By. If nothing decides
  /// it, it may be exported if \p Buffer depends on what the callers provide.
  void addBounds(SourceLocation Loc, Mechanism By = Mechanism::None,
                 const Expr *Buffer = nullptr) {
    if (add(ObligationCategory::Bounds, Loc, By) && Buffer)
      BoundsObligations.push_back({Buffer, Out.Obligations.size() - 1});
  }

  /// Adds an obligation of category \p C at \p Loc about one level \p Level
  /// of indirection of \p Value (see ValueObligation), decided by \p By; for
  /// an Escape obligation, of storing it into the object a member function
  /// is called on if \p IntoThis (ExportKind::Into). \returns whether it was
  /// added.
  bool addValueObligation(ObligationCategory C, SourceLocation Loc,
                          llvm::ArrayRef<const Expr *> Values, ValueLevel Level,
                          Mechanism By = Mechanism::None,
                          bool IntoThis = false) {
    if (!add(C, Loc, By))
      return false;
    ValueObligations.push_back({{Values.begin(), Values.end()},
                                Values.size() == 1 ? Level : ValueLevel::Inner,
                                Out.Obligations.size() - 1,
                                IntoThis});
    return true;
  }

  /// \returns whether assigning \p RHS to \p LHS stores a pointer computed
  /// from the one stored there already (`p = p + n`), as `p += n` does: no
  /// new value escapes.
  static bool storesOffsetOf(const Expr *LHS, const Expr *RHS) {
    const auto *BO = dyn_cast<BinaryOperator>(RHS->IgnoreParenImpCasts());
    if (!BO || (BO->getOpcode() != BO_Add && BO->getOpcode() != BO_Sub))
      return false;
    const Expr *Ptr = offsetPointer(BO);
    return Ptr && designateSame(Ptr, LHS);
  }

  /// \returns whether the glvalues \p A and \p B (or the values loaded from
  /// them) designate the same object: they name the same variable, or the
  /// same member of, element of (by the same index), or object pointed to by
  /// what designates the same.
  static bool designateSame(const Expr *A, const Expr *B) {
    A = A->IgnoreParenImpCasts();
    B = B->IgnoreParenImpCasts();
    if (A->getStmtClass() != B->getStmtClass())
      return false;
    if (isa<CXXThisExpr>(A))
      return true;
    if (const auto *DA = dyn_cast<DeclRefExpr>(A))
      return DA->getDecl() == cast<DeclRefExpr>(B)->getDecl();
    if (const auto *MA = dyn_cast<MemberExpr>(A)) {
      const auto *MB = cast<MemberExpr>(B);
      return MA->getMemberDecl() == MB->getMemberDecl() &&
             MA->isArrow() == MB->isArrow() &&
             designateSame(MA->getBase(), MB->getBase());
    }
    if (const auto *UA = dyn_cast<UnaryOperator>(A)) {
      const auto *UB = cast<UnaryOperator>(B);
      return UA->getOpcode() == UO_Deref && UB->getOpcode() == UO_Deref &&
             designateSame(UA->getSubExpr(), UB->getSubExpr());
    }
    if (const auto *AA = dyn_cast<ArraySubscriptExpr>(A)) {
      const auto *AB = cast<ArraySubscriptExpr>(B);
      if (!designateSame(AA->getBase(), AB->getBase()))
        return false;
      const auto *IA =
          dyn_cast<IntegerLiteral>(AA->getIdx()->IgnoreParenImpCasts());
      const auto *IB =
          dyn_cast<IntegerLiteral>(AB->getIdx()->IgnoreParenImpCasts());
      if (IA && IB)
        return llvm::APInt::isSameValue(IA->getValue(), IB->getValue());
      return designateSame(AA->getIdx(), AB->getIdx());
    }
    return false;
  }

  bool isNullPointer(const Expr *E) const {
    return E->isNullPointerConstant(Ctx, Expr::NPC_ValueDependentIsNotNull);
  }

  /// \returns \p E without the conversions that hide what it points to: to
  /// `void *`, and from a pointer to an integer (`(uintptr_t)p` launders it;
  /// converting the integer back is a Cast obligation where it is done), and
  /// the integer conversions that follow.
  static const Expr *withoutErasure(const Expr *E) {
    const Expr *Result = E;
    while (true) {
      const auto *CE = dyn_cast<CastExpr>(E->IgnoreParens());
      if (!CE)
        return Result;
      switch (CE->getCastKind()) {
      case CK_NoOp:
      case CK_IntegralCast:
        break;
      case CK_BitCast:
        if (!CE->getType()->isVoidPointerType())
          return Result;
        Result = CE->getSubExpr();
        break;
      case CK_PointerToIntegral:
        Result = CE->getSubExpr();
        break;
      default:
        return Result;
      }
      E = CE->getSubExpr();
    }
  }

  /// \returns what the argument \p Arg, for a parameter of type
  /// \p ParamType, passes a callee that may not be known, if it may do
  /// anything with it that only the caller can make safe
  /// (UnsafetyScoreModel.md, Virtual, indirect and unresolved calls): the
  /// object a reference designates,
  /// or a pointer (through a conversion to `void *` or to an integer, also
  /// one an integer local is initialized with), as
  /// which a value holding pointers counts; nothing for a null pointer
  /// constant.
  std::optional<UnknownArgument> getUnknownArgument(const Expr *Arg,
                                                    QualType ParamType) {
    if (Arg->isInstantiationDependent() || isNullPointer(Arg))
      return std::nullopt;
    if (ParamType->isReferenceType())
      return UnknownArgument::Reference;
    const Expr *Value = withoutErasure(Arg);
    // An integer local a pointer is converted to where it is initialized
    // (`long v = (long)p; ext(v);`) passes the pointer.
    if (Value->getType()->isIntegerType())
      if (const auto *DRE = dyn_cast<DeclRefExpr>(Value->IgnoreParenImpCasts()))
        if (const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
            VD && VD->isLocalVarDecl() && VD->getInit())
          Value = withoutErasure(VD->getInit());
    if (Value->getType()->isObjCObjectPointerType())
      return UnknownArgument::Object;
    if (Value->getType()->isObjectPointerType())
      return UnknownArgument::Pointer;
    // A type-erased callable constructed here holds what it wraps (whose
    // captures its type does not show), as when it is stored.
    const Expr *Peeled = Value->IgnoreImplicit();
    if (const auto *Construct = dyn_cast<CXXConstructExpr>(Peeled);
        Construct && Construct->getConstructor() &&
        lifetimes::isStdCallableWrapperType(
            Construct->getConstructor()->getParent()))
      return llvm::any_of(escapedValues(Value),
                          [&](const Expr *E) {
                            return storesPointer(withoutErasure(E));
                          })
                 ? std::optional(UnknownArgument::Pointer)
                 : std::nullopt;
    // A holder of Objective-C object pointers only passes objects.
    if (storesPointer(Value))
      return Value->getType()->isRecordType() &&
                     !Holders.holdsBesidesObjects(Value->getType())
                 ? UnknownArgument::Object
                 : UnknownArgument::Pointer;
    return std::nullopt;
  }

  /// Notes, for the arguments \p Args of a call whose callee may not be
  /// known, the parameters declared `noescape` (\p IsNoEscape), whose
  /// annotation is trusted unchecked as that of \p Trusted (trustUnchecked;
  /// \p Holder if it holds the pointer called), if any.
  void noteNoEscape(llvm::MutableArrayRef<PendingArgument> Args,
                    llvm::function_ref<bool(unsigned)> IsNoEscape,
                    const NamedDecl *Trusted, bool Holder) {
    if (!Trusted)
      return;
    for (PendingArgument &Arg : Args)
      if (IsNoEscape(Arg.Param))
        Arg.NoEscape = trustUnchecked(Trusted, Holder);
  }

  /// As noteNoEscape, for an indirect call \p Call, whose callee's type
  /// \p Proto declares the parameters `noescape`, trusted as the declaration
  /// holding the pointer (getCalleeHolder), if the call names one.
  void noteNoEscape(const CallExpr *Call,
                    llvm::MutableArrayRef<PendingArgument> Args,
                    const FunctionProtoType *Proto) {
    if (Proto)
      noteNoEscape(
          Args,
          [&](unsigned I) {
            return I < Proto->getNumParams() &&
                   Proto->getExtParameterInfo(I).isNoEscape();
          },
          getCalleeHolder(Call), /*Holder=*/true);
  }

  /// As noteNoEscape, for a call of \p Callee, which the link unit may not
  /// define, trusted as its declaration if no definition is found.
  void noteNoEscape(const FunctionDecl &Callee,
                    llvm::MutableArrayRef<PendingArgument> Args) {
    noteNoEscape(
        Args,
        [&](unsigned I) {
          return I < Callee.getNumParams() &&
                 Callee.getParamDecl(I)->hasAttr<NoEscapeAttr>();
        },
        &Callee, /*Holder=*/false);
  }

  /// \returns the declaration holding the pointer to a function, member
  /// function or block that the indirect call \p Call calls, if the call
  /// names it (through `*` and `.*`): a variable, a parameter or a field.
  static const DeclaratorDecl *getCalleeHolder(const CallExpr *Call) {
    const Expr *E = Call->getCallee();
    while (true) {
      E = E->IgnoreParenImpCasts();
      if (const auto *UO = dyn_cast<UnaryOperator>(E);
          UO && UO->getOpcode() == UO_Deref)
        E = UO->getSubExpr();
      else if (const auto *BO = dyn_cast<BinaryOperator>(E);
               BO && BO->isPtrMemOp())
        E = BO->getRHS();
      else
        break;
    }
    const ValueDecl *D = nullptr;
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E))
      D = DRE->getDecl();
    else if (const auto *ME = dyn_cast<MemberExpr>(E))
      D = ME->getMemberDecl();
    return isa_and_nonnull<VarDecl, FieldDecl>(D) ? cast<DeclaratorDecl>(D)
                                                  : nullptr;
  }

  /// \returns the entity of \p D, a declaration whose annotations an
  /// obligation trusts unchecked (Mechanism::UncheckedAnnotation), recording
  /// where the contributor sees it (UnsafetyScoreEntitySummary::
  /// TrustedDeclarations); none if it has no entity or no location, and then
  /// nothing is trusted. \p Holder if \p D holds the pointer called, whose
  /// callee is not known (TrustedDeclaration::Holder).
  std::optional<EntityId> trustUnchecked(const NamedDecl *D, bool Holder) {
    std::optional<FileLocation> L = locate(D->getLocation());
    std::optional<EntityId> Id = L ? AddEntity(D) : std::nullopt;
    if (Id)
      TrustedDeclarations.insert(
          {*Id, "", hasInternalLinkage(D),
           DeclarationLocation{L->File, L->Line, L->Column, L->Expansion},
           Holder});
    return Id;
  }

  /// \returns the entity of the class \p RD of the extraction configuration
  /// whose dereferences are trusted (of its template, for a specialization:
  /// the configuration names templates), located where it is defined; none
  /// if it has no entity or no location, and then nothing is trusted.
  std::optional<EntityId> trustConfigured(const CXXRecordDecl *RD) {
    if (const auto *Spec = dyn_cast<ClassTemplateSpecializationDecl>(RD))
      RD = Spec->getSpecializedTemplate()->getTemplatedDecl();
    if (const CXXRecordDecl *Def = RD->getDefinition())
      RD = Def;
    return trustUnchecked(RD, /*Holder=*/false);
  }

  /// \returns the entity standing for the callee of the indirect call at
  /// \p Loc that names no declaration holding the pointer
  /// (getUnknownCalleeUSR), whose type's annotations are trusted unchecked,
  /// located at the call, if it has a location.
  std::optional<EntityId> trustUnknownCallee(SourceLocation Loc) {
    std::optional<FileLocation> L = locate(Loc);
    if (!L)
      return std::nullopt;
    std::optional<EntityId> Id = AddUnknownCallee(
        getUnknownCalleeUSR(Files[L->File], L->Line, L->Column, L->Expansion));
    if (!Id)
      return std::nullopt;
    TrustedDeclarations.insert(
        {*Id, "(indirect callee)", /*Internal=*/false,
         DeclarationLocation{L->File, L->Line, L->Column, L->Expansion},
         /*Holder=*/true});
    return Id;
  }

  /// \returns whether storing the value of \p E lets a pointer escape: it
  /// is a pointer, or holds one (PointerHolders), or is a block literal
  /// capturing what holds one (its type does not show what it captures).
  /// If \p Escaping, what an owner class owns is not counted
  /// (PointerHolders::holdsEscaping): storing the owner keeps it alive.
  bool storesPointer(const Expr *E, bool Escaping = false) {
    auto Holds = [&](QualType T) {
      return Escaping ? Holders.holdsEscaping(T) : Holders.holds(T);
    };
    const auto *Block = dyn_cast<BlockExpr>(E->IgnoreParenImpCasts());
    // A pointer to an Objective-C object is one, though ARC retains it
    // (addEscapes).
    if (!Block)
      return Holds(E->getType()) || E->getType()->isObjCObjectPointerType();
    const BlockDecl *BD = Block->getBlockDecl();
    return BD->capturesCXXThis() ||
           llvm::any_of(BD->captures(), [&](const BlockDecl::Capture &C) {
             return C.isByRef() || Holds(C.getVariable()->getType());
           });
  }

  /// \returns whether storing the value of \p E lets no pointer escape only
  /// because an owner class owns what it holds (storesPointer with and
  /// without Escaping disagree); \p Owner is set to that class
  /// (PointerHolders::findOwner), if found.
  bool storesOwned(const Expr *E, const CXXRecordDecl *&Owner) {
    if (storesPointer(E, /*Escaping=*/true) || !storesPointer(E))
      return false;
    if (const auto *Block = dyn_cast<BlockExpr>(E->IgnoreParenImpCasts())) {
      for (const BlockDecl::Capture &C : Block->getBlockDecl()->captures())
        if ((Owner = Holders.findOwner(C.getVariable()->getType())))
          break;
    } else {
      Owner = Holders.findOwner(E->getType());
    }
    return true;
  }

  /// Adds the Escape obligation, at \p Loc, of a store that lets no pointer
  /// escape only because the owner class \p Owner (if found; storesOwned)
  /// owns what is stored, discharged by it (Mechanism::OwnerInvariant) and
  /// naming it, so that the report shows what it is trusted for. A standard
  /// smart pointer, which no summary locates, is named by none.
  void addOwnedEscape(SourceLocation Loc, const CXXRecordDecl *Owner) {
    if (add(ObligationCategory::Escape, Loc, Mechanism::OwnerInvariant) &&
        Owner && !isTrackedSmartPointer(Owner))
      Out.Obligations.back().Trusts = trustOwner(Owner);
  }

  /// \returns whether the pointer \p E is a fresh allocation, which is the
  /// function's own (SmartPointerKnowledge::isFreshAllocation), or an object
  /// constructed in one, or the value of a local variable that only ever
  /// holds those or null (isFreshLocal); \p Allocator is set to an allocator
  /// of the configuration it trusts, if any.
  bool isFreshValue(const Expr *E, const FunctionDecl **Allocator) {
    E = E->IgnoreImplicit()->IgnoreParenCasts();
    if (const auto *New = dyn_cast<CXXNewExpr>(E);
        New && New->getNumPlacementArgs())
      return llvm::all_of(New->placement_arguments(), [&](const Expr *Arg) {
        return !Arg->getType()->isPointerType() || isFreshValue(Arg, Allocator);
      });
    if (Pointers.isFreshAllocation(E, Allocator))
      return true;
    const auto *DRE = dyn_cast<DeclRefExpr>(E);
    const auto *V = DRE ? dyn_cast<VarDecl>(DRE->getDecl()) : nullptr;
    return V && isFreshLocal(V, Allocator);
  }

  /// \returns whether \p V is a local pointer variable (not a parameter,
  /// not static, not `__block`, not a reference) that is given only fresh
  /// allocations or null (isFreshValue), at least one fresh allocation, and
  /// whose value nothing else changes (FreshLocalFinder), so that any value
  /// it has where it is read is one of those. It is decided once, a
  /// variable whose decision is being made (`p = q; q = p;`) is not one.
  bool isFreshLocal(const VarDecl *V, const FunctionDecl **Allocator) {
    auto [It, Inserted] = FreshLocals.try_emplace(V, false, nullptr);
    if (!Inserted) {
      if (It->second.first && It->second.second && Allocator)
        *Allocator = It->second.second;
      return It->second.first;
    }
    QualType T = V->getType();
    if (isa<ParmVarDecl>(V) || !V->hasLocalStorage() || V->isInitCapture() ||
        V->isExceptionVariable() || V->hasAttr<BlocksAttr>() ||
        !T->isPointerType() || T->isDependentType() || T.isVolatileQualified())
      return false;
    const auto *Owner = dyn_cast_or_null<Decl>(V->getParentFunctionOrMethod());
    const Stmt *Body = Owner ? Owner->getBody() : nullptr;
    if (!Body)
      return false;
    bool AnyFresh = false;
    const FunctionDecl *Configured = nullptr;
    auto IsFresh = [&](const Expr *Value) {
      if (isNullPointer(Value))
        return true;
      const FunctionDecl *By = nullptr;
      if (!isFreshValue(Value, &By))
        return false;
      AnyFresh = true;
      Configured = Configured ? Configured : By;
      return true;
    };
    if (const Expr *Init = V->getInit(); Init && !IsFresh(Init))
      return false;
    // One scan per body, for all its variables: a scan per variable would
    // be quadratic in generated functions with thousands of locals.
    std::unique_ptr<FreshLocalFinder> &Finder = FreshLocalFinders[Body];
    if (!Finder) {
      Finder = std::make_unique<FreshLocalFinder>();
      Finder->TraverseStmt(Body);
    }
    // IsFresh may scan other bodies, which leaves *Finder where it is.
    const FreshLocalFinder &F = *Finder;
    if (F.Changed.contains(V) || !llvm::all_of(F.Assigned.lookup(V), IsFresh) ||
        !AnyFresh)
      return false;
    // isFreshValue may have grown the map.
    FreshLocals[V] = {true, Configured};
    if (Configured && Allocator)
      *Allocator = Configured;
    return true;
  }

  /// Adds the Escape obligation, at \p Loc, of storing \p Init where it
  /// outlives the function (into the object a member function is called on
  /// if \p IntoThis, ExportKind::Into): one for the store, whatever it
  /// stores (escapedValues: those holding pointers, storesPointer), or, if
  /// \p Target, the type of what is initialized, is a reference, for the
  /// reference bound to \p Init. It is about the outer level of a single
  /// pointer stored, decided if that only points to static storage, or if
  /// \p Constant (a constant initializer), as all it stores then does.
  void addEscapes(const Expr *Init, QualType Target, SourceLocation Loc,
                  bool IntoThis = false, bool Constant = false) {
    if (!Target.isNull() && Target->isDependentType())
      return;
    bool Reference = !Target.isNull() && Target->isReferenceType();
    addEscapes({{Init, Reference,
                 Reference || Target.isNull() || Target->isRecordType() ||
                         Target->isArrayType()
                     ? QualType()
                     : Target}},
               Loc, IntoThis, Constant);
  }

  /// What a store stores: a value, or the object a reference bound to it
  /// designates, and the type of the storage it is stored in, if known (a
  /// variable or member of a scalar type).
  struct Stored {
    const Expr *Init;
    bool ByReference = false;
    QualType Into = QualType();
  };

  /// As above, for one store of all of \p Inits (the arguments a container
  /// is given to store, say): one Escape obligation for them all. Under ARC,
  /// an Objective-C object pointer stored into storage of an Objective-C
  /// object pointer type that is not `__unsafe_unretained` is retained
  /// (Mechanism::ObjCArc): the storage's type, or, where it is not known
  /// (an element of an aggregate, of a container), the type of what is
  /// stored before conversions to `void *` or integers (ARC infers
  /// `__strong` for it, also as a template argument). Each value decides on
  /// its own: the obligation is about those ARC does not retain, if any.
  /// If only what owner classes own would escape, the obligation is
  /// discharged by the first of them (addOwnedEscape).
  void addEscapes(llvm::ArrayRef<Stored> Inits, SourceLocation Loc,
                  bool IntoThis = false, bool Constant = false) {
    llvm::SmallVector<const Expr *, 1> Values;
    llvm::SmallVector<const Expr *, 1> Retained;
    ValueLevel Level = ValueLevel::Inner;
    bool Static = true;
    // Whether each value is static storage or a fresh allocation, which is
    // the function's own (`m_buffer = static_cast<T *>(malloc(n))`, or a
    // local only given those, isFreshValue), and the allocator of the
    // configuration trusted to return one.
    bool StaticOrFresh = true;
    const FunctionDecl *Allocator = nullptr;
    // Whether a value lets no pointer escape only as an owner class owns
    // what it holds (storesOwned), and the first such class.
    bool Owned = false;
    const CXXRecordDecl *Owner = nullptr;
    for (const Stored &S : Inits) {
      if (S.Init->isInstantiationDependent())
        continue;
      if (S.ByReference) {
        Values.push_back(S.Init);
        Level = ValueLevel::Object;
        Static =
            Static && !staticStorageOf(S.Init, ValueLevel::Object).isNull();
        StaticOrFresh = StaticOrFresh && Static;
        continue;
      }
      llvm::SmallVector<const Expr *, 1> References;
      llvm::SmallVector<const Expr *, 1> Escaped =
          escapedValues(S.Init, &References);
      for (const Expr *Reference : References) {
        Values.push_back(Reference);
        Level = ValueLevel::Object;
        Static =
            Static && !staticStorageOf(Reference, ValueLevel::Object).isNull();
        StaticOrFresh = StaticOrFresh && Static;
      }
      for (const Expr *Kept : Escaped) {
        const Expr *Value = withoutErasure(Kept);
        if (!storesPointer(Value, /*Escaping=*/true)) {
          const CXXRecordDecl *ValueOwner = nullptr;
          if (storesOwned(Value, ValueOwner)) {
            Owned = true;
            Owner = Owner ? Owner : ValueOwner;
          }
          continue;
        }
        QualType Into = S.Into.isNull() ? Kept->getType() : S.Into;
        if (Ctx.getLangOpts().ObjCAutoRefCount &&
            Into->isObjCObjectPointerType() &&
            Into.getObjCLifetime() != Qualifiers::OCL_ExplicitNone) {
          Retained.push_back(Value);
          continue;
        }
        Values.push_back(Value);
        bool Pointer = isDataPointerType(Value->getType());
        Level = Pointer ? ValueLevel::Pointer : ValueLevel::Inner;
        bool StaticValue =
            Pointer ? !staticStorageOf(Value, ValueLevel::Pointer).isNull()
                    : Pointers.isFromStaticStorageType(Value);
        Static = Static && StaticValue;
        StaticOrFresh =
            StaticOrFresh &&
            (StaticValue || (Pointer && isFreshValue(Value, &Allocator)));
      }
    }
    if (Values.empty()) {
      if (!Retained.empty())
        addValueObligation(ObligationCategory::Escape, Loc, Retained,
                           ValueLevel::Pointer, Mechanism::ObjCArc, IntoThis);
      else if (Owned)
        addOwnedEscape(Loc, Owner);
      return;
    }
    Mechanism By = Constant || Static ? Mechanism::StaticStorage
                   : !StaticOrFresh   ? Mechanism::None
                   : Allocator        ? Mechanism::Configured
                                      : Mechanism::FreshAllocation;
    if (addValueObligation(ObligationCategory::Escape, Loc, Values, Level, By,
                           IntoThis) &&
        By == Mechanism::Configured) {
      Obligation &O = Out.Obligations.back();
      if (!(O.Trusts = trustUnchecked(Allocator, /*Holder=*/false)))
        O.By = Mechanism::None;
    }
  }

  /// \returns what initializing (or assigning) an object with \p E stores
  /// in it: the value of \p E (as written: withoutErasure gives the pointer
  /// it may erase), nothing for a null pointer
  /// constant or a value-initialization (zero), the elements of a braced
  /// list (or of a parenthesized aggregate initialization), what a default
  /// member initializer or argument stores, or, for a construction, what it
  /// copies (by a copy or move constructor that is not user-provided, or of
  /// a system header), or the object it constructs (by another constructor
  /// of a system header given arguments; for a type-erased callable, what
  /// it wraps, whose levels its type does not show). Nothing for a
  /// construction given nothing, nor for one in place by a user-provided
  /// constructor, whose code stores what it is given in the object it
  /// constructs, a field of its `this`: those are its Into exports, charged
  /// at the construction unless the object is storage of the caller's own.
  /// A temporary such a constructor constructs is the caller's own, and what
  /// stores it copies what it was given, if its class holds pointers: its
  /// arguments, as for a braced list (`G = Holder(&local)`). The elements of
  /// an aggregate bound to its reference members are added to
  /// \p References instead, if given.
  llvm::SmallVector<const Expr *, 1> escapedValues(
      const Expr *E,
      llvm::SmallVectorImpl<const Expr *> *References = nullptr) const {
    bool Temporary = false;
    while (true) {
      E = E->IgnoreParens();
      Temporary |= isa<MaterializeTemporaryExpr, CXXBindTemporaryExpr>(E);
      if (const auto *FE = dyn_cast<FullExpr>(E))
        E = FE->getSubExpr();
      else if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E))
        E = MTE->getSubExpr();
      else if (const auto *BTE = dyn_cast<CXXBindTemporaryExpr>(E))
        E = BTE->getSubExpr();
      else if (const auto *DIE = dyn_cast<CXXDefaultInitExpr>(E))
        E = DIE->getExpr();
      else if (const auto *DAE = dyn_cast<CXXDefaultArgExpr>(E))
        E = DAE->getExpr();
      else if (const auto *IL = dyn_cast<CXXStdInitializerListExpr>(E))
        E = IL->getSubExpr();
      else if (const auto *CE = dyn_cast<CastExpr>(E);
               CE && (CE->getCastKind() == CK_NoOp ||
                      CE->getCastKind() == CK_ConstructorConversion))
        E = CE->getSubExpr();
      else
        break;
    }
    if (isa<ImplicitValueInitExpr>(E) || isNullPointer(E))
      return {};
    auto Elements = [&](llvm::ArrayRef<const Expr *> Inits, const Expr *Filler,
                        const FieldDecl *UnionField) {
      llvm::SmallVector<const Expr *, 1> Values;
      forEachElement(E->getType(), Inits, UnionField,
                     [&](const Expr *Init, QualType Target) {
                       if (Target->isReferenceType() && References)
                         References->push_back(Init);
                       else if (!Target->isReferenceType())
                         llvm::append_range(Values,
                                            escapedValues(Init, References));
                     });
      if (Filler)
        llvm::append_range(Values, escapedValues(Filler, References));
      return Values;
    };
    if (const auto *ILE = dyn_cast<InitListExpr>(E)) {
      if (const InitListExpr *Semantic = ILE->getSemanticForm())
        ILE = Semantic;
      return Elements(ILE->inits(),
                      ILE->hasArrayFiller() ? ILE->getArrayFiller() : nullptr,
                      ILE->getInitializedFieldInUnion());
    }
    if (const auto *PLE = dyn_cast<CXXParenListInitExpr>(E))
      return Elements(PLE->getInitExprs(), PLE->getArrayFiller(),
                      PLE->getInitializedFieldInUnion());
    if (const auto *Loop = dyn_cast<ArrayInitLoopExpr>(E))
      return escapedValues(Loop->getCommonExpr()->getSourceExpr(), References);
    // A standard factory constructs the object the smart pointer it returns
    // owns from what it is given (`std::make_unique<T>(&x)`), which its type
    // does not show, as a smart pointer adopts a raw pointer (below).
    if (const auto *Call = dyn_cast<CallExpr>(E);
        Call && isStdSmartPointerFactory(Call->getDirectCallee())) {
      llvm::SmallVector<const Expr *, 1> Values;
      for (const Expr *Arg : Call->arguments())
        llvm::append_range(Values, escapedValues(Arg));
      return Values;
    }
    const auto *Construct = dyn_cast<CXXConstructExpr>(E);
    if (!Construct)
      return {E};
    const CXXConstructorDecl *Ctor = getConstructorCalled(Construct);
    if (!Ctor)
      return {E};
    bool IsSystem = System.isSystem(Ctor);
    if (!Construct->getNumArgs())
      return {};
    if (!IsSystem && Ctor->isUserProvided()) {
      // What a class holding no pointers is given does not escape into it.
      if (Ctor->isCopyOrMoveConstructor() ||
          (!Temporary && !isa<CXXTemporaryObjectExpr>(Construct)) ||
          !Holders.holds(Construct->getType()))
        return {};
      llvm::SmallVector<const Expr *, 1> Values;
      for (const Expr *Arg : Construct->arguments())
        llvm::append_range(Values, escapedValues(Arg));
      return Values;
    }
    if (Ctor->isCopyOrMoveConstructor())
      return escapedValues(Construct->getArg(0), References);
    if (!IsSystem)
      return {};
    // A smart pointer adopts the raw pointer it is given, which its type
    // does not show; an aliasing one escapes where it is constructed.
    if (isStdSmartPointer(Ctor->getParent())) {
      if (isAliasingConstruction(Construct))
        return {};
      llvm::SmallVector<const Expr *, 1> Values;
      for (const Expr *Arg : Construct->arguments())
        if (Arg->getType()->isPointerType())
          llvm::append_range(Values, escapedValues(Arg));
      return Values;
    }
    if (!lifetimes::isStdCallableWrapperType(Ctor->getParent()))
      return {E};
    llvm::SmallVector<const Expr *, 1> Values;
    for (const Expr *Arg : Construct->arguments())
      llvm::append_range(Values, escapedValues(Arg));
    return Values;
  }

  /// \returns whether \p FD is a standard function constructing an object
  /// owned by the smart pointer it returns from its arguments
  /// (`std::make_unique`, `std::make_shared`, `std::allocate_shared`).
  bool isStdSmartPointerFactory(const FunctionDecl *FD) const {
    if (!FD || !FD->isInStdNamespace() || !FD->getIdentifier() ||
        !System.isSystem(FD))
      return false;
    return llvm::is_contained({"make_unique", "make_shared", "allocate_shared"},
                              FD->getName());
  }

  /// \returns whether \p Construct constructs a smart pointer sharing the
  /// ownership another one has, but pointing to what a raw pointer it is
  /// given points to (`std::shared_ptr<T>(owner, p)`), which nothing keeps
  /// alive.
  static bool isAliasingConstruction(const CXXConstructExpr *Construct) {
    const CXXConstructorDecl *Ctor = Construct->getConstructor();
    if (!isStdSmartPointer(Ctor->getParent()) || Construct->getNumArgs() != 2)
      return false;
    return isStdSmartPointer(Construct->getArg(0)
                                 ->getType()
                                 .getNonReferenceType()
                                 ->getAsCXXRecordDecl()) &&
           Construct->getArg(1)->getType()->isPointerType();
  }

  /// Where storing into an object lands, as far as escapes go.
  enum class StoreTarget {
    /// Storage of the contributor's own: storing in it lets nothing escape.
    Own,
    /// The object a member function is called on (`this`), or what it holds
    /// by value: whether it escapes is up to the caller (ExportKind::Into).
    This,
    /// Anything else: what is stored escapes.
    Other,
  };

  /// \returns where a store into what the glvalue \p E designates lands:
  /// storage of the contributor's own is a variable of automatic storage
  /// duration of its own that is not a reference (a parameter passed by
  /// value among them, a capture a lambda copies, a structured binding of
  /// such a variable), or a temporary, or a member or element of one,
  /// reached without a pointer; the object a member function is called on
  /// is `this`, or a member or element of it, reached likewise, but not in
  /// a block, which may run once the object is gone.
  StoreTarget classifyStorage(const Expr *E) const {
    while (true) {
      E = E->IgnoreParens();
      if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E);
          ICE && (ICE->getCastKind() == CK_NoOp ||
                  ICE->getCastKind() == CK_DerivedToBase ||
                  ICE->getCastKind() == CK_UncheckedDerivedToBase)) {
        E = ICE->getSubExpr();
        continue;
      }
      if (const auto *ME = dyn_cast<MemberExpr>(E);
          ME && isa<FieldDecl, IndirectFieldDecl>(ME->getMemberDecl())) {
        if (ME->isArrow())
          return classifyPointee(ME->getBase());
        E = ME->getBase();
        continue;
      }
      if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E);
          ASE && isArray(ASE->getBase())) {
        E = ASE->getBase()->IgnoreParenImpCasts();
        continue;
      }
      if (const auto *UO = dyn_cast<UnaryOperator>(E);
          UO && UO->getOpcode() == UO_Deref)
        return classifyPointee(UO->getSubExpr());
      break;
    }
    if (E->isPRValue() || isa<MaterializeTemporaryExpr>(E))
      return StoreTarget::Own;
    const auto *DRE = dyn_cast<DeclRefExpr>(E);
    if (!DRE)
      return StoreTarget::Other;
    const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
    if (const auto *B = dyn_cast<BindingDecl>(DRE->getDecl()))
      VD = dyn_cast_or_null<VarDecl>(B->getDecomposedDecl());
    if (!VD || !VD->hasLocalStorage() || VD->getType()->isReferenceType() ||
        holdsReferences(VD->getType()))
      return StoreTarget::Other;
    if (!DRE->refersToEnclosingVariableOrCapture())
      return StoreTarget::Own;
    // A capture a lambda copies is a field of the closure.
    const auto *MD = dyn_cast_or_null<CXXMethodDecl>(Root);
    if (!MD || !MD->getParent()->isLambda() || EmittedElsewhere)
      return StoreTarget::Other;
    for (const LambdaCapture &C : MD->getParent()->captures())
      if (C.capturesVariable() && C.getCapturedVar() == VD)
        return C.getCaptureKind() == LCK_ByCopy ? StoreTarget::Own
                                                : StoreTarget::Other;
    return StoreTarget::Other;
  }

  /// \returns where a store into what the pointer (or iterator) \p E points
  /// to lands (see classifyStorage): the object `this` points to, what `&x`
  /// or an array that decays designate, or the object a standard iterator
  /// was obtained from (`x.begin()`, `std::begin(x)`, `std::back_inserter
  /// (x)`), offset or not. Anything else is Other.
  StoreTarget classifyPointee(const Expr *E) const {
    while (true) {
      E = ignoreTemporaries(E);
      if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E)) {
        if (ICE->getCastKind() == CK_ArrayToPointerDecay)
          return classifyStorage(ICE->getSubExpr());
        if (ICE->getCastKind() == CK_BitCast ||
            ICE->getCastKind() == CK_DerivedToBase ||
            ICE->getCastKind() == CK_UncheckedDerivedToBase) {
          E = ICE->getSubExpr();
          continue;
        }
        return StoreTarget::Other;
      }
      if (const auto *BO = dyn_cast<BinaryOperator>(E);
          BO && (BO->getOpcode() == BO_Add || BO->getOpcode() == BO_Sub)) {
        E = BO->getLHS()->getType()->isIntegerType() ? BO->getRHS()
                                                     : BO->getLHS();
        continue;
      }
      break;
    }
    if (isThis(E))
      return EmittedElsewhere ? StoreTarget::Other : StoreTarget::This;
    if (const auto *UO = dyn_cast<UnaryOperator>(E);
        UO && UO->getOpcode() == UO_AddrOf)
      return classifyStorage(UO->getSubExpr());
    if (const auto *Construct = dyn_cast<CXXConstructExpr>(E);
        Construct && Construct->getNumArgs() == 1 &&
        Construct->getConstructor()->isCopyOrMoveConstructor())
      return classifyPointee(Construct->getArg(0));
    // An iterator a system function obtains from an object.
    if (const auto *Call = dyn_cast<CallExpr>(E)) {
      const FunctionDecl *Callee = Call->getDirectCallee();
      if (!Callee || !System.isSystem(Callee))
        return StoreTarget::Other;
      if (const auto *MCE = dyn_cast<CXXMemberCallExpr>(Call)) {
        const Expr *Object = MCE->getImplicitObjectArgument();
        if (!Object)
          return StoreTarget::Other;
        return Object->getType()->isPointerType() ? classifyPointee(Object)
                                                  : classifyElements(Object);
      }
      if (Call->getNumArgs() && Callee->getNumParams() &&
          Callee->getParamDecl(0)->getType()->isReferenceType())
        return classifyElements(Call->getArg(0));
    }
    return StoreTarget::Other;
  }

  /// \returns where a store into the elements of the container or range
  /// the glvalue \p E designates lands: where it is, unless it is a view
  /// (isView), whose elements are elsewhere.
  StoreTarget classifyElements(const Expr *E) const {
    return isView(E->getType()) ? StoreTarget::Other : classifyStorage(E);
  }

  /// \returns whether an object of type \p T refers to objects it does not
  /// own: a view (a `gsl::Pointer` type, `std::span`, `std::basic_string_view`,
  /// `std::reference_wrapper`), or one that holds references
  /// (holdsReferences).
  static bool isView(QualType T) {
    T = T.getNonReferenceType();
    if (lifetimes::isGslPointerType(T))
      return true;
    if (llvm::is_contained({"span", "basic_string_view", "reference_wrapper"},
                           getStdClassName(T->getAsCXXRecordDecl())))
      return true;
    return holdsReferences(T);
  }

  /// \returns whether an object of type \p T holds references, through
  /// which storing in it (assigning it as a whole, `std::tuple<int *&>`)
  /// stores elsewhere: a field or base of reference type, or a class
  /// template specialized with a reference type.
  static bool holdsReferences(QualType T, unsigned Depth = 0) {
    const auto *RD = T->getAsCXXRecordDecl();
    if (!RD || !(RD = RD->getDefinition()) || Depth > 4)
      return false;
    if (const auto *Spec = dyn_cast<ClassTemplateSpecializationDecl>(RD)) {
      bool Holds = false;
      forEachTypeArgument(
          Spec, [&](QualType Arg) { Holds = Holds || Arg->isReferenceType(); });
      if (Holds)
        return true;
    }
    return anyFieldOrBaseType(*RD, [&](QualType Member) {
      return Member->isReferenceType() || holdsReferences(Member, Depth + 1);
    });
  }

  /// \returns the type of the object of static storage duration what the
  /// level \p Level of \p E is about is (Mechanism::StaticStorage: it
  /// outlives any storage), as it is before a conversion (to `void *`, to a
  /// base class), or the type it is converted to if only that holds
  /// pointers (`Box *` of static bytes): for a pointer, what it points to
  /// (`void` for a null pointer); for a glvalue, the object it designates. A
  /// null type if it may be anything else.
  QualType staticStorageOf(const Expr *E, ValueLevel Level) const {
    // Of a pointer a reference to one designates, too.
    E = E->IgnoreParens();
    if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E))
      E = MTE->getSubExpr()->IgnoreParens();
    if (Level == ValueLevel::Pointer) {
      if (E->isNullPointerConstant(Ctx, Expr::NPC_ValueDependentIsNotNull))
        return Ctx.VoidTy;
      if (isa<ObjCStringLiteral>(E))
        return E->getType()->getPointeeType();
      // What an object of a static storage type of the configuration holds.
      if (E->getType()->isPointerType() && Pointers.isFromStaticStorageType(E))
        return E->getType()->getPointeeType();
      // Of either operand, the one that holds pointers.
      if (const auto *CO = dyn_cast<ConditionalOperator>(E)) {
        QualType T = staticStorageOf(CO->getTrueExpr(), Level);
        QualType F = staticStorageOf(CO->getFalseExpr(), Level);
        return T.isNull() || F.isNull() ? QualType() : Holders.holds(T) ? T : F;
      }
      if (const auto *BO = dyn_cast<BinaryOperator>(E);
          BO && BO->getOpcode() == BO_Comma)
        return staticStorageOf(BO->getRHS(), Level);
      if (const auto *UO = dyn_cast<UnaryOperator>(E);
          UO && UO->getOpcode() == UO_AddrOf)
        return staticStorageOf(UO->getSubExpr(), ValueLevel::Object);
      if (const auto *Cast = dyn_cast<CastExpr>(E)) {
        switch (Cast->getCastKind()) {
        case CK_NoOp:
        case CK_BitCast:
        case CK_DerivedToBase:
        case CK_UncheckedDerivedToBase:
        case CK_BaseToDerived: {
          // Of the object and the type it is converted to, the one that
          // holds pointers (`reinterpret_cast<Box *>(Bytes)`).
          QualType T = staticStorageOf(Cast->getSubExpr(), Level);
          QualType To = Cast->getType()->getPointeeType();
          return T.isNull() || Holders.holds(T) || !Holders.holds(To) ? T : To;
        }
        case CK_ArrayToPointerDecay:
        case CK_FunctionToPointerDecay:
          return staticStorageOf(Cast->getSubExpr(), ValueLevel::Object);
        default:
          break;
        }
      }
      return QualType();
    }
    if (Level != ValueLevel::Object)
      return QualType();
    if (isa<StringLiteral, PredefinedExpr>(E))
      return E->getType();
    if (const auto *CL = dyn_cast<CompoundLiteralExpr>(E))
      return CL->isFileScope() ? E->getType() : QualType();
    if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E);
        ICE && (ICE->getCastKind() == CK_NoOp ||
                ICE->getCastKind() == CK_DerivedToBase ||
                ICE->getCastKind() == CK_UncheckedDerivedToBase))
      return staticStorageOf(ICE->getSubExpr(), Level);
    // A part of an object of static storage duration is one.
    const Expr *Whole = nullptr;
    ValueLevel WholeLevel = ValueLevel::Pointer;
    if (const auto *ME = dyn_cast<MemberExpr>(E)) {
      // A reference member designates what it is bound to.
      if (ME->getMemberDecl()->getType()->isReferenceType())
        return QualType();
      Whole = ME->getBase();
      if (!ME->isArrow())
        WholeLevel = ValueLevel::Object;
    } else if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E)) {
      Whole = ASE->getBase();
    } else if (const auto *UO = dyn_cast<UnaryOperator>(E);
               UO && UO->getOpcode() == UO_Deref) {
      return staticStorageOf(UO->getSubExpr(), ValueLevel::Pointer);
    }
    if (Whole)
      return staticStorageOf(Whole, WholeLevel).isNull() ? QualType()
                                                         : E->getType();
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E)) {
      if (isa<FunctionDecl>(DRE->getDecl()))
        return E->getType();
      const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
      if (VD && VD->hasGlobalStorage() &&
          VD->getTLSKind() == VarDecl::TLS_None &&
          !VD->getType()->isReferenceType())
        return VD->getType();
    }
    return QualType();
  }

  /// \returns whether \p RD is a holder of the standard library that may
  /// keep pointers it is given: a smart pointer, a type-erased callable
  /// (`std::function`) or `std::any`, which may hold anything, or a
  /// container (a `gsl::Owner`, as Sema declares the standard containers),
  /// `std::optional` or the like, one of whose type arguments holds
  /// pointers (`std::vector<int *>`, not `std::string`).
  bool mayHoldPointers(const CXXRecordDecl *RD) {
    if (!RD || !RD->isInStdNamespace())
      return false;
    if (isStdSmartPointer(RD) || lifetimes::isStdCallableWrapperType(RD) ||
        getStdClassName(RD) == "any")
      return true;
    const auto *Spec = dyn_cast<ClassTemplateSpecializationDecl>(RD);
    if (!Spec || !(lifetimes::isGslOwnerType(RD) ||
                   llvm::is_contained({"optional", "variant", "pair", "tuple"},
                                      getStdClassName(RD))))
      return false;
    bool Holds = false;
    forEachTypeArgument(
        Spec, [&](QualType Arg) { Holds = Holds || Holders.holds(Arg); });
    return Holds;
  }

  /// \returns whether the member function \p FD of a system header only
  /// looks objects up in the object it is called on, storing nothing of what
  /// it is given.
  static bool isLookup(const FunctionDecl &FD) {
    return FD.getIdentifier() &&
           llvm::is_contained({"find", "count", "contains", "lower_bound",
                               "upper_bound", "equal_range", "erase", "remove",
                               "at"},
                              FD.getName());
  }

  /// \returns the arguments of \p Callee, a function of a system header that
  /// gives the pointers they are given to another thread, if it is one: the
  /// argument of the thread `pthread_create` starts, the context of the work
  /// `dispatch_async_f` and the like run later, and everything `std::async`
  /// is given (the callable, with its captures, and the arguments it
  /// forwards). No attribute of the C headers says so.
  static std::optional<llvm::SmallVector<unsigned, 2>>
  getKeptArguments(const FunctionDecl &Callee) {
    if (!Callee.getIdentifier())
      return std::nullopt;
    llvm::StringRef Name = Callee.getName();
    using Indices = llvm::SmallVector<unsigned, 2>;
    if (Callee.isInStdNamespace()) {
      if (Name != "async")
        return std::nullopt;
      Indices All;
      for (unsigned I = 0; I < Callee.getNumParams(); ++I)
        All.push_back(I);
      return All;
    }
    if (Name == "pthread_create")
      return Indices{3};
    if (Name == "dispatch_async_f" || Name == "dispatch_barrier_async_f")
      return Indices{1};
    if (Name == "dispatch_after_f" || Name == "dispatch_group_async_f")
      return Indices{2};
    return std::nullopt;
  }

  /// Adds the Escape obligations of the call \p Call of \p Callee, a
  /// function of a system header, which no summary says what it stores:
  ///  - of the arguments it gives another thread (getKeptArguments);
  ///  - of the arguments for its parameters declared `lifetime_capture_by`
  ///    (as Sema declares those of the standard containers that store
  ///    views) a target that is not storage of the contributor's own;
  ///  - of a block it is given for a parameter not declared `noescape`,
  ///    which it may call once it returns (as `dispatch_async` does);
  ///  - of each other argument holding pointers (a pointer, or what holds
  ///    one: a struct, a view, a closure) of a member function that is not
  ///    `const` nor a lookup (isLookup) of a holder that may keep them
  ///    (mayHoldPointers: `v.push_back(p)`, `u.reset(p)`, `f = ...`), if its
  ///    object is not storage of the contributor's own (into the object a
  ///    member function is called on if it is that): one per argument. An
  ///    argument of class type passed by value (an iterator, an allocator)
  ///    stores nothing but an initializer list.
  /// What the free functions of the library (the algorithms, `std::swap`)
  /// store is not looked for.
  void addSystemStoreEscapes(const CallExpr *Call, const FunctionDecl &Callee) {
    if (std::optional<llvm::SmallVector<unsigned, 2>> Kept =
            getKeptArguments(Callee)) {
      for (unsigned I : *Kept)
        if (I < Call->getNumArgs())
          addEscapes(Call->getArg(I), QualType(),
                     Call->getArg(I)->getExprLoc());
      return;
    }
    lifetimes::FunctionCallInfo Info(Call);
    bool HasObject = lifetimes::hasImplicitObjectArg(Callee);
    // Where storing in what the argument \p I designates (the object, for an
    // implicit object argument that is a pointer) lands.
    auto TargetOf = [&](unsigned I) {
      if (I >= Info.Args.size())
        return StoreTarget::Other;
      const Expr *Target = Info.Args[I];
      if (I == 0 && HasObject && Target->getType()->isPointerType())
        return classifyPointee(Target);
      return classifyStorage(Target);
    };
    const auto *MD = dyn_cast<CXXMethodDecl>(&Callee);
    StoreTarget Holder = StoreTarget::Own;
    if (HasObject && MD && !MD->isConst() && !isLookup(Callee) &&
        mayHoldPointers(MD->getParent()))
      Holder = TargetOf(0);
    // What the holder is given to store, one store.
    llvm::SmallVector<Stored, 2> Kept;
    SourceLocation KeptLoc;
    for (const ParmVarDecl *P : Callee.parameters()) {
      unsigned I = P->getFunctionScopeIndex() + HasObject;
      if (I >= Info.Args.size())
        continue;
      const Expr *Arg = Info.Args[I];
      QualType T = P->getType();
      SourceLocation Loc = Arg->getExprLoc();
      if (P->hasAttr<LifetimeCaptureByAttr>()) {
        StoreTarget Worst = StoreTarget::Own;
        for (const auto *A : P->specific_attrs<LifetimeCaptureByAttr>())
          for (int Index : A->params())
            Worst = std::max(Worst,
                             Index >= 0 ? TargetOf(Index) : StoreTarget::Other);
        if (Worst != StoreTarget::Own)
          addEscapes(Arg, QualType(), Loc, Worst == StoreTarget::This);
        continue;
      }
      if (T->isBlockPointerType()) {
        if (!P->hasAttr<NoEscapeAttr>())
          addEscapes(Arg, QualType(), Loc);
        continue;
      }
      if (Holder == StoreTarget::Own ||
          (!T->isReferenceType() && T->isRecordType() &&
           !isa<CXXStdInitializerListExpr>(Arg->IgnoreImplicit())))
        continue;
      if (Kept.empty())
        KeptLoc = Loc;
      // An lvalue holding no pointer, given to a non-const lvalue reference
      // (`emplace_back(Args &&...)` given `x`), may be kept by reference
      // (`std::reference_wrapper`).
      Kept.push_back({Arg, T->isLValueReferenceType() &&
                               !T.getNonReferenceType().isConstQualified() &&
                               !storesPointer(Arg)});
    }
    addEscapes(Kept, KeptLoc, Holder == StoreTarget::This);
  }

  /// Adds the Escape obligation of the byte copy \p Call (getByteCopy:
  /// `memcpy`, `memmove` and the like) if where it copies is not storage of
  /// the contributor's own and what it copies (the type its source points
  /// to, before a conversion to `void *`) holds pointers.
  void addByteCopyEscapes(const CallExpr *Call, const ByteCopy &Copy) {
    if (Copy.Dest >= Call->getNumArgs() || Copy.Source >= Call->getNumArgs())
      return;
    StoreTarget Target = classifyPointee(Call->getArg(Copy.Dest));
    if (Target == StoreTarget::Own)
      return;
    const Expr *Source = Call->getArg(Copy.Source);
    QualType Pointee = withoutErasure(Source)->getType()->getPointeeType();
    if (Pointee.isNull() || Pointee->isVoidType() || !Holders.holds(Pointee))
      return;
    addValueObligation(ObligationCategory::Escape, Source->getExprLoc(), Source,
                       ValueLevel::Inner, Mechanism::None,
                       Target == StoreTarget::This);
  }

  /// Adds the Escape obligations of the call \p Call that stores what it is
  /// given where no code of the link unit is charged for it
  /// (UnsafetyScoreModel.md, Escapes):
  ///  - a byte copy (addByteCopyEscapes);
  ///  - an assignment operator that is trivial, defaulted or of a system
  ///    header, of what it assigns, if the object it assigns is not storage
  ///    of the contributor's own (a user-provided one exports what it
  ///    stores in its `this`, ExportKind::Into);
  ///  - another function of a system header (addSystemStoreEscapes);
  ///  - a function of the link unit given a callable wrapper it may keep
  ///    (addKeptClosureEscapes).
  void addCallEscapes(const CallExpr *Call) {
    const FunctionDecl *Callee = Call->getDirectCallee();
    if (!Callee || Call->isInstantiationDependent())
      return;
    if (std::optional<ByteCopy> Copy = getByteCopy(*Callee)) {
      addByteCopyEscapes(Call, *Copy);
      return;
    }
    bool IsSystem = System.isSystem(Callee);
    if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(Call);
        Op && Op->getOperator() == OO_Equal && Op->getNumArgs() == 2) {
      const auto *MD = dyn_cast<CXXMethodDecl>(Callee);
      StoreTarget Target = classifyStorage(Op->getArg(0));
      if (MD && (IsSystem || MD->isTrivial() || MD->isDefaulted()) &&
          Target != StoreTarget::Own)
        addEscapes(Op->getArg(1), QualType(), Op->getOperatorLoc(),
                   Target == StoreTarget::This);
      return;
    }
    if (IsSystem)
      addSystemStoreEscapes(Call, *Callee);
    else
      addKeptClosureEscapes(Call, *Callee);
  }

  /// Adds the Escape obligation of the objects a closure captures by
  /// reference, for each callable wrapper (`std::function`, or one of the
  /// configuration: SmartPointerKnowledge::isCallableWrapper) the call \p
  /// Call of \p Callee gives a parameter that takes it over (by value or by
  /// rvalue reference, not `noescape`): the callee may keep the wrapper, and
  /// the closure in it, past the call (`m_types.add([&validate] { ... })`),
  /// as storing it would. One that only calls it takes it by const
  /// reference.
  void addKeptClosureEscapes(const CallExpr *Call, const FunctionDecl &Callee) {
    lifetimes::FunctionCallInfo Info(Call);
    for (auto [I, Arg] : llvm::enumerate(Info.Args)) {
      const ParmVarDecl *P = lifetimes::getParamForArg(Callee, I);
      if (!P || P->hasAttr<NoEscapeAttr>() ||
          P->getType()->isLValueReferenceType() ||
          !Pointers.isCallableWrapper(
              P->getType().getNonReferenceType()->getAsCXXRecordDecl()))
        continue;
      const LambdaExpr *L = getClosure(Arg);
      if (!L)
        continue;
      llvm::SmallVector<Stored, 2> Kept;
      for (auto [C, Init] : llvm::zip(L->captures(), L->capture_inits()))
        if (C.capturesVariable() && C.getCaptureKind() == LCK_ByRef && Init)
          Kept.push_back({Init, /*ByReference=*/true});
      if (!Kept.empty())
        addEscapes(Kept, Arg->getExprLoc());
    }
  }

  /// \returns the lambda \p E is the closure of: the lambda itself, a
  /// callable wrapper constructed from (or a copy of) one, a move of one (a
  /// call giving its argument as an xvalue of its type: `std::move`,
  /// `std::forward`, a project's own), or a local variable initialized from
  /// one (`auto l = [&v] { ... }; m.add(l)`, `Fn f = [&v] { ... };
  /// m.add(std::move(f))`).
  const LambdaExpr *getClosure(const Expr *E) const {
    for (unsigned Depth = 0; Depth < 8; ++Depth) {
      E = E->IgnoreImplicit()->IgnoreParens();
      if (const auto *L = dyn_cast<LambdaExpr>(E))
        return L;
      if (const auto *Construct = dyn_cast<CXXConstructExpr>(E);
          Construct && Construct->getNumArgs() &&
          llvm::all_of(llvm::drop_begin(Construct->arguments()),
                       llvm::IsaPred<CXXDefaultArgExpr>))
        E = Construct->getArg(0);
      else if (const auto *Cast = dyn_cast<CXXFunctionalCastExpr>(E))
        E = Cast->getSubExpr();
      else if (const auto *Call = dyn_cast<CallExpr>(E);
               Call && Call->getNumArgs() == 1 && Call->isXValue() &&
               Ctx.hasSameUnqualifiedType(Call->getType(),
                                          Call->getArg(0)->getType()))
        E = Call->getArg(0);
      else if (const auto *Ref = dyn_cast<DeclRefExpr>(E)) {
        const auto *VD = dyn_cast<VarDecl>(Ref->getDecl());
        if (!VD || isa<ParmVarDecl>(VD) || !VD->hasLocalStorage() ||
            !VD->getInit())
          return nullptr;
        E = VD->getInit();
      } else
        return nullptr;
    }
    return nullptr;
  }

  /// Adds the Escape obligations of what the new-expression \p E stores in
  /// the object it allocates, which outlives the function, unless it
  /// constructs it in storage of the contributor's own (`new (&local) T`).
  void addNewEscapes(const CXXNewExpr *E) {
    const Expr *Init = E->getInitializer();
    if (!Init)
      return;
    if (E->getNumPlacementArgs() &&
        classifyPointee(E->getPlacementArg(0)) == StoreTarget::Own)
      return;
    noteNotOwnConstructions(Init);
    QualType T = E->getAllocatedType();
    if (const auto *PLE = dyn_cast<ParenListExpr>(Init)) {
      for (const Expr *Element : PLE->exprs())
        addEscapes(Element, T, E->getExprLoc());
      return;
    }
    addEscapes(Init, T, E->getExprLoc());
  }

  /// Notes the constructions, in the initializer \p E of an object that is
  /// not storage of the contributor's own (a variable of static or thread
  /// storage duration, what `new` allocates, an exception), that construct
  /// it or its elements: what their constructor stores in the object they
  /// construct escapes (ExportKind::Into). \p Static if the object is of
  /// static storage duration (not thread-local), outliving anything.
  void noteNotOwnConstructions(const Expr *E, bool Static = false) {
    if (!E)
      return;
    E = ignoreTemporaries(E);
    if (const auto *Construct = dyn_cast<CXXConstructExpr>(E)) {
      NotOwnConstructions.insert(Construct);
      if (Static)
        StaticConstructions.insert(Construct);
    } else if (const auto *ILE = dyn_cast<InitListExpr>(E)) {
      if (const InitListExpr *Semantic = ILE->getSemanticForm())
        ILE = Semantic;
      for (const Expr *Init : ILE->inits())
        noteNotOwnConstructions(Init, Static);
      if (ILE->hasArrayFiller())
        noteNotOwnConstructions(ILE->getArrayFiller(), Static);
    } else if (const auto *PLE = dyn_cast<CXXParenListInitExpr>(E)) {
      for (const Expr *Init : PLE->getInitExprs())
        noteNotOwnConstructions(Init, Static);
      noteNotOwnConstructions(PLE->getArrayFiller(), Static);
    } else if (const auto *PLE = dyn_cast<ParenListExpr>(E)) {
      for (const Expr *Init : PLE->exprs())
        noteNotOwnConstructions(Init, Static);
    }
  }

  /// \returns the origin of what the obligation \p V is about: the pointer,
  /// or the object a reference designates, at its outer level; what the
  /// values depend on (Derived) below it.
  static ParameterOrigin traceValueObligation(const ValueObligation &V,
                                              const ParameterOrigins &Origins) {
    ParameterOrigin O;
    for (const Expr *Value : V.Values)
      O.join(V.Level == ValueLevel::Object ? Origins.traceObject(Value)
                                           : Origins.trace(Value));
    if (V.Level == ValueLevel::Inner)
      O.downgrade();
    return O;
  }

  /// Exports the caller-only obligations (see isCallerOnly) of \p FD, those
  /// of Out.Obligations from \p FirstObligation on, that nothing decides and
  /// whose operand depends on what the callers provide, per \p Origins. Null
  /// obligations, and the other obligations the function can check itself,
  /// stay in the body.
  void exportObligations(const FunctionDecl &FD,
                         const ParameterOrigins &Origins,
                         size_t FirstObligation) {
    auto Export = [&](size_t Index, const ParameterOrigin &Origin) {
      Obligation &O = Out.Obligations[Index];
      assert(isCallerOnly(O.Category) && "exporting what the callee checks");
      if (O.By != Mechanism::None || !Origin.dependsOnCaller())
        return;
      // What a static storage wrapper (or an immediate function) converts is
      // its own doing, whatever it is given: `"abc"_span8` views the
      // characters as bytes.
      if (O.Category == ObligationCategory::Cast &&
          (FD.isConsteval() || Pointers.isStaticStorageWrapper(&FD)))
        return;
      // Only the parameters that may carry what the obligation is about. A
      // parameter declared `noescape` promises the callers that it does not
      // escape, but only a checked promise is kept: the whole-program step
      // charges its escapes in the body if the annotation is trusted, which
      // it is if any copy of the definition trusts it
      // (FunctionDefinition::Annotations).
      ParameterOrigin From = getCarriers(Origin, FD, O.Category);
      if (From.Params.none() && !From.Closure)
        return;
      std::optional<unsigned> Param = getParam(From, FD);
      // An obligation that depends on several parameters (or on the
      // captures of a lambda) is an Opaque export of the lowest of them,
      // `this` (ImplicitObjectParam) standing for the captures: a call
      // forwarding that one moves it to its caller.
      bool Several = !Param;
      if (Several)
        Param = From.Params.any() &&
                        From.Params.find_first() < int(FD.getNumParams())
                    ? unsigned(From.Params.find_first())
                    : ImplicitObjectParam;
      // What a call knows about its argument is about an address, or what a
      // view refers to: a value passed by value (an integer, a union, a
      // struct of pointers) is Opaque. So is what an accessor of a view
      // exports about the object (isViewAccessor). Whether the function may
      // end what it is given before using it is not looked for: the
      // whole-program step only lets the lifetime safety analysis of a
      // caller decide a Lifetime obligation if the analysis vouches for the
      // function (FunctionDefinition::LifetimeVouched), which trusts it to
      // see that.
      bool Decidable = false;
      if (!Several && *Param == ImplicitObjectParam) {
        Decidable = O.Category != ObligationCategory::Lifetime;
      } else if (!Several) {
        QualType T = FD.getParamDecl(*Param)->getType();
        Decidable = passesAddress(T) || isViewType(T);
      }
      ExportKind Kind = From.K == ParameterOrigin::Exact && Decidable
                            ? ExportKind::Argument
                            : ExportKind::Opaque;
      ExportCounts::Slot Slot = *ExportCounts::getSlot(O.Category, Kind);
      // What the caller provides is its to decide; a value of the
      // function's own the operand may also be is the function's, charged
      // in the body once: the obligation stays there, and the parameter
      // exports one too.
      if (From.Local) {
        Out.ExportedFor[*Param][Slot] = 1;
      } else {
        O.By = Mechanism::Exported;
        O.Param = Param;
        O.Export = Kind;
      }
      // A Lifetime or Escape obligation of a value that may come from
      // several parameters is exported for each of them (as the call of a
      // helper given each would be charged), at most one in each slot; a
      // Bounds, Cast or Union obligation, for the lowest only.
      if (Several && (O.Category == ObligationCategory::Lifetime ||
                      O.Category == ObligationCategory::Escape))
        for (unsigned I : From.Params.set_bits())
          if (unsigned P = I < FD.getNumParams() ? I : ImplicitObjectParam;
              P != *Param && (P == ImplicitObjectParam ||
                              holdsPointers(FD.getParamDecl(P)->getType())))
            Out.ExportedFor[P][Slot] = 1;
    };
    for (auto [Site, Pointer, Index] : LifetimeObligations)
      Export(Index, Origins.trace(Pointer));
    // Of the casts that depend on `this`, only a downcast of exactly `this`
    // (`static_cast<D &>(*this)`, or through a copy or reference bound to
    // it) is up to the callers: they know what type the object has. A cast
    // or union read of what is reached through it (a field, `&m_x`) is
    // charged in the body, once. So is, in a lambda, one of a capture (the
    // captured `this`, `*this`, a variable): the captures are the fields of
    // the closure object. With a parameter, that part is Local.
    auto KeepObjectInBody = [&](ParameterOrigin &Origin, bool Downcast) {
      unsigned This = FD.getNumParams();
      Origin.Local |= Origin.Closure;
      Origin.Closure = false;
      if (Origin.Params.size() > This && Origin.Params.test(This) &&
          !(Downcast && Origin.K == ParameterOrigin::Exact && !Origin.Part &&
            Origin.getParam() == This)) {
        Origin.Params.reset(This);
        Origin.Local = true;
      }
    };
    for (auto [Operand, Object, Downcast, Index] : CastObligations) {
      // What it converts: the value of its operand (an integer parameter
      // converted to a pointer is Derived from it), or for a cast to a
      // reference type the object it designates (reinterpreting the
      // function's own copy of a parameter is not up to the caller).
      ParameterOrigin Origin =
          Object ? Origins.traceObject(Operand) : Origins.trace(Operand);
      KeepObjectInBody(Origin, Downcast);
      Export(Index, Origin);
    }
    for (auto [Member, Index] : UnionObligations) {
      ParameterOrigin Origin = traceUnionObject(Member, FD, Origins);
      KeepObjectInBody(Origin, false);
      Export(Index, Origin);
    }
    // The parameters some escape depends on (UnsafetyScoreModel.md,
    // Annotations).
    EscapingParams = llvm::SmallBitVector(FD.getNumParams());
    auto NoteEscape = [&](size_t Index, const ParameterOrigin &Origin) {
      const Obligation &O = Out.Obligations[Index];
      if (O.Category != ObligationCategory::Escape || O.By != Mechanism::None ||
          !Origin.dependsOnCaller())
        return;
      for (unsigned I : Origin.Params.set_bits())
        if (I < FD.getNumParams())
          EscapingParams.set(I);
    };
    for (const ValueObligation &V : ValueObligations) {
      ParameterOrigin Origin = traceValueObligation(V, Origins);
      NoteEscape(V.Index, Origin);
      if (!V.IntoThis) {
        Export(V.Index, Origin);
        continue;
      }
      // A store into the object a member function is called on is up to
      // where its callers have the object, whatever is stored, but for
      // what is only reached through the object itself (`m_buffer =
      // inlineBuffer()`, `m_next = this`): storing that lets nothing new
      // escape the object.
      Obligation &O = Out.Obligations[V.Index];
      if (O.By == Mechanism::None && reachedOnlyThroughThis(FD, Origin)) {
        O.By = Mechanism::OwnStorage;
        continue;
      }
      if (O.By == Mechanism::None && exportsForObject(&FD)) {
        O.By = Mechanism::Exported;
        O.Export = ExportKind::Into;
        O.Param = ImplicitObjectParam;
      }
    }
    for (auto [Index, Param, Level] : ParamEscapes) {
      ParameterOrigin O = ParameterOrigin::exact(Param, FD.getNumParams());
      if (Level == ValueLevel::Inner)
        O.downgrade();
      NoteEscape(Index, O);
      Export(Index, O);
    }
    // The extent of an array is that of its type, whatever the caller
    // passes.
    for (auto [Buffer, Index] : BoundsObligations)
      if (!isArray(Buffer))
        Export(Index, Origins.trace(Buffer));
    keepExcessInBody(FirstObligation);
  }

  /// Of the exported obligations from \p FirstObligation on of a category
  /// no call decides (Bounds, Cast, Union), keeps the first in source order
  /// for each parameter exported and charges the others in the body: each
  /// call pays one (a function exports at most one of each slot,
  /// ExportCounts::capPerSlot), and the excess is the function's, so that
  /// casting a parameter a hundred times costs 99 and one per call.
  void keepExcessInBody(size_t FirstObligation) {
    auto Key = [](const Obligation &O) {
      return std::tie(O.File, O.Line, O.Column, O.Expansion, O.Ordinal);
    };
    std::map<std::pair<unsigned, ObligationCategory>, size_t> First;
    auto IsCandidate = [](const Obligation &O) {
      return O.By == Mechanism::Exported &&
             llvm::is_contained({ObligationCategory::Bounds,
                                 ObligationCategory::Cast,
                                 ObligationCategory::Union},
                                O.Category);
    };
    for (size_t I = FirstObligation; I < Out.Obligations.size(); ++I) {
      const Obligation &O = Out.Obligations[I];
      if (!IsCandidate(O))
        continue;
      auto [It, Inserted] = First.try_emplace({*O.Param, O.Category}, I);
      if (!Inserted && Key(O) < Key(Out.Obligations[It->second]))
        It->second = I;
    }
    for (size_t I = FirstObligation; I < Out.Obligations.size(); ++I) {
      Obligation &O = Out.Obligations[I];
      if (IsCandidate(O) && First.at({*O.Param, O.Category}) != I) {
        O.By = Mechanism::None;
        O.Export = ExportKind::Argument;
        O.Param.reset();
      }
    }
  }

  /// \returns whether obligations of category \p C (any category, if none)
  /// that depend on the origin \p I of \p FD (a parameter, or `this`
  /// numbered after them; see ParameterOrigin) may be exported for it. For
  /// `this`, Lifetime obligations are only exported by the accessors of a
  /// view (isViewAccessor). A view that knows its extent (knowsExtent) lets
  /// the function keep what it indexes through it in bounds.
  bool mayExportFor(const FunctionDecl &FD, unsigned I,
                    std::optional<ObligationCategory> C) const {
    if (I == FD.getNumParams())
      return exportsForObject(&FD) &&
             (!C || isExportedForObject(*C) ||
              (*C == ObligationCategory::Lifetime && isViewAccessor(&FD)));
    if (I >= FD.getNumParams())
      return false;
    QualType T = FD.getParamDecl(I)->getType();
    return mayCarry(T, Ctx) &&
           !(C == ObligationCategory::Bounds && Pointers.knowsExtent(T));
  }

  /// \returns \p Origin with only the parameters of \p FD (or `this`) that
  /// obligations of category \p C (any, if none) may be exported for; of
  /// several, or for a value that may be one of the function's own too
  /// (ParameterOrigin::Local), only those that may pass a pointer (not a
  /// `Weight` of floats): a variable used with a parameter that holds no
  /// pointer is not reached through it. A value that may be one that could
  /// pass a pointer but takes no export (`this` for a Lifetime obligation,
  /// a view knowing its extent for a Bounds one) is the function's to
  /// decide, as it is alone: Local.
  ParameterOrigin getCarriers(const ParameterOrigin &Origin,
                              const FunctionDecl &FD,
                              std::optional<ObligationCategory> C) {
    ParameterOrigin From = Origin;
    llvm::SmallBitVector Holding = Origin.Params;
    for (unsigned I : Origin.Params.set_bits()) {
      bool Carries = mayExportFor(FD, I, C);
      if (!Carries) {
        From.Params.reset(I);
        From.Local |= I >= FD.getNumParams() ||
                      mayCarry(FD.getParamDecl(I)->getType(), Ctx);
      }
      if (!Carries || (I < FD.getNumParams() &&
                       !holdsPointers(FD.getParamDecl(I)->getType())))
        Holding.reset(I);
    }
    if (From.Local || (From.Params.count() > 1 && Holding.any()))
      From.Params = std::move(Holding);
    return From;
  }

  /// \returns whether a parameter of type \p T may pass a pointer: it is a
  /// pointer or reference, or of a class holding pointers (PointerHolders).
  bool holdsPointers(QualType T) {
    return passesAddress(T) || T->isMemberPointerType() ||
           (T->isRecordType() && Holders.holds(T));
  }

  /// \returns whether a value with the origin \p O in \p FD is only reached
  /// through the object a member function is called on: `this`, a part of
  /// it, or what is loaded through it or a call given only it returns.
  static bool reachedOnlyThroughThis(const FunctionDecl &FD,
                                     const ParameterOrigin &O) {
    return exportsForObject(&FD) && !O.Local && !O.Closure &&
           getParam(O, FD) == ImplicitObjectParam;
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
    if (const auto *P = dyn_cast_or_null<ParmVarDecl>(getRootVariable(Base));
        P && !P->getType()->isReferenceType() &&
        P->getDeclContext() == static_cast<const DeclContext *>(&FD)) {
      ParameterOrigin O =
          ParameterOrigin::exact(P->getFunctionScopeIndex(), FD.getNumParams());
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
      addAddressTaken(Fn);
  }

  /// Records the definition of the function \p FD, if it has a location,
  /// and that its callers are not all known when it is `main` or a
  /// constructor or destructor function, which the program's startup and
  /// exit call, or overrides a method of a system header, which system code
  /// may call.
  void addDefinition(const FunctionDecl *FD) {
    const auto *MD = dyn_cast<CXXMethodDecl>(FD);
    // The runtime calls `main` and the functions it runs before or after it.
    if (FD->isMain() || FD->hasAttr<ConstructorAttr>() ||
        FD->hasAttr<DestructorAttr>() || (MD && overridesSystemMethod(MD)))
      addAddressTaken(FD);
    std::optional<FileLocation> L = locate(FD->getLocation());
    if (!L)
      return;
    FunctionDefinition Def;
    Def.File = L->File;
    Def.Line = L->Line;
    Def.Column = L->Column;
    Def.Expansion = L->Expansion;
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
    Def.NonNullReturn = requiresNonNullReturn(*FD);
    Out.Definition = Def;
  }

  /// Records the annotations of the definition \p FD reports list
  /// (UnsafetyScoreModel.md, Annotations): `noescape` written on the
  /// definition (which the analysis checks) of a parameter some escape
  /// depends on, or that a call forwards, trusted if its warning is enabled
  /// and silent; and every `lifetimebound` of the definition (on a
  /// parameter, or on the implicit object parameter), trusted unchecked.
  /// Once its obligations are exported and its calls recorded.
  void addAnnotations(const FunctionDecl &FD) {
    if (!Out.Definition)
      return;
    std::vector<CheckedAnnotation> &Annotations = Out.Definition->Annotations;
    for (const ParmVarDecl *P : FD.parameters()) {
      unsigned I = P->getFunctionScopeIndex();
      if (!P->hasAttr<NoEscapeAttr>() ||
          (!EscapingParams.test(I) &&
           llvm::none_of(Out.Calls, [&](const CallSite &C) {
             return llvm::any_of(C.Arguments, [&](const CallArgument &A) {
               return A.Forwards == I;
             });
           })))
        continue;
      CheckedAnnotation A{AnnotationKind::NoEscape, I};
      A.ParamName = P->getName().str();
      if (std::optional<llvm::StringRef> Why =
              Lifetimes.whyNoEscapeUntrusted(FD, *P)) {
        A.Trusted = false;
        A.Reason = Why->str();
      }
      insertAnnotation(Annotations, A);
    }
    // What a constructor is given for a `lifetimebound` parameter flows into
    // the object it constructs.
    if (isa<CXXConstructorDecl>(FD))
      return;
    for (const ParmVarDecl *P : FD.parameters())
      if (P->hasAttr<LifetimeBoundAttr>()) {
        CheckedAnnotation A{AnnotationKind::LifetimeBound,
                            P->getFunctionScopeIndex()};
        A.ParamName = P->getName().str();
        insertAnnotation(Annotations, A);
      }
    if (const auto *MD = dyn_cast<CXXMethodDecl>(&FD);
        MD && lifetimes::getImplicitObjectParamLifetimeBoundAttr(MD))
      insertAnnotation(Annotations,
                       {AnnotationKind::LifetimeBound, ImplicitObjectParam});
  }

  /// Notes on the definition of \p FD that it is a boundary function of
  /// the extraction configuration (AnnotationKind::Boundary): the
  /// whole-program step charges what it exports once at its definition,
  /// not at its calls, and reports list it with the pattern matching it.
  void addBoundary(const FunctionDecl &FD) {
    if (!Out.Definition)
      return;
    if (std::optional<llvm::StringRef> Pattern = Pointers.boundaryPattern(&FD))
      insertAnnotation(Out.Definition->Annotations,
                       {AnnotationKind::Boundary, ImplicitObjectParam,
                        /*Trusted=*/true, Pattern->str()});
  }

  static void insertAnnotation(std::vector<CheckedAnnotation> &Annotations,
                               const CheckedAnnotation &A) {
    auto It = llvm::lower_bound(
        Annotations, A,
        [](const CheckedAnnotation &L, const CheckedAnnotation &R) {
          return L.key() < R.key();
        });
    if (It == Annotations.end() || It->key() != A.key())
      Annotations.insert(It, A);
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

  /// Notes that \p Fn may be called where no call shows it.
  void addAddressTaken(const FunctionDecl *Fn) {
    Fn = getInvokedFunction(Fn);
    if (!mayExport(Fn))
      return;
    if (std::optional<EntityId> Id = AddEntity(Fn))
      AddressTaken.insert(*Id);
  }

  /// Notes that the call operators of \p RD may be called where no call
  /// shows it.
  void addCallOperators(const CXXRecordDecl *RD) {
    if (!RD)
      return;
    for (const Decl *D : RD->decls()) {
      if (const auto *MD = dyn_cast<CXXMethodDecl>(D);
          MD && MD->getOverloadedOperator() == OO_Call && !MD->isTemplated())
        addAddressTaken(MD);
      if (const auto *FTD = dyn_cast<FunctionTemplateDecl>(D);
          FTD && FTD->getTemplatedDecl()->getOverloadedOperator() == OO_Call)
        for (const FunctionDecl *Spec : FTD->specializations())
          addAddressTaken(Spec);
    }
  }

  /// Notes what the call of a function of a system header with \p Args may
  /// call outside system headers: the call operators of the objects it is
  /// given (a comparator, a functor stored in a `std::function`). Its code
  /// is not looked into: a function it may call back is one the scored code
  /// names or passes, which makes it address-taken.
  void addSystemCall(llvm::ArrayRef<const Expr *> Args) {
    for (const Expr *Arg : Args) {
      const CXXRecordDecl *RD =
          Arg->getType().getNonReferenceType()->getAsCXXRecordDecl();
      if (RD && !RD->isLambda() && !System.isSystem(RD))
        addCallOperators(RD);
    }
  }

  /// Notes that \p Callee is called where no call is recorded, by implicit
  /// code. What a system function or an implicit function (a defaulted
  /// assignment, say, which has no summary) calls is not looked into.
  void addImplicitCall(const FunctionDecl *Callee) {
    if (!System.isSystem(Callee) && !Callee->isImplicit())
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
  /// \p Callee stops the program: it is declared non-null, and a sanitizer
  /// checking that traps.
  bool trapsOnNullArgument(const FunctionDecl *Callee, const ParmVarDecl *Param,
                           SourceLocation Loc) const {
    if (!Callee || !Param || !Param->getType()->isPointerType())
      return false;
    if (hasNonNullAttribute(*Callee, Param->getFunctionScopeIndex()) &&
        trappedBy(SanitizerKind::NonnullAttribute, Loc))
      return true;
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
        Args.push_back({Arg, Param->getFunctionScopeIndex(), Param->getType()});
    return Args;
  }

  /// Records the call \p Call at \p Loc. Objective-C message sends are not
  /// calls recorded, nor calls of system functions, which are modeled instead.
  void addCall(const CallExpr *Call, SourceLocation Loc) {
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
        addSystemCall(llvm::ArrayRef(Call->getArgs(), Call->getNumArgs()));
        return;
      }
      Callee = getInvokedFunction(Callee);
      // Functions without code of their own are not summarized: what they
      // call is called where no call shows it.
      if (Callee->isImplicit()) {
        addImplicitCall(Callee);
        return;
      }
      Kind = CallKind::Direct;
      // The overrides of a system method are called where no call shows it
      // (overridesSystemMethod).
      if (const auto *MD = dyn_cast<CXXMethodDecl>(Callee);
          MD && MD->isVirtual())
        Callee = resolveVirtual(Call, MD, Kind);
    }

    if (Signature) {
      Pending.Args = getArguments(Call, *Signature);
      if (lifetimes::FunctionCallInfo Info(Call);
          exportsForObject(Signature) &&
          lifetimes::hasImplicitObjectArg(*Signature) && !Info.Args.empty()) {
        Pending.Object = Info.Args.front();
        Pending.StoresIntoObject = !cast<CXXMethodDecl>(Signature)->isConst();
        Pending.AccessesThroughObject = isViewAccessor(Signature);
      }
    } else {
      Pending.Args = getPendingIndirectArguments(Call);
    }
    // What a callee that may not be known may do with the arguments: a block
    // literal called at once is known.
    if (Kind == CallKind::Indirect) {
      Pending.Unknown = !isa<BlockExpr>(
          Call->getCallee()->IgnoreParenImpCasts()->IgnoreImplicit());
      if (Pending.Unknown && !Signature) {
        noteNoEscape(Call, Pending.Args, getCalleePrototype(Call));
        // The non-null result the type of the callee declares is trusted,
        // as that of the declaration holding the pointer, if the call names
        // one, or else as that of an unknown callee (`get_fn()()`). (A
        // type-erased callable's result is only `_Nonnull` by instantiating
        // a system template.)
        if (declaresNonNullResult(Call)) {
          if (const DeclaratorDecl *Holder = getCalleeHolder(Call))
            addTrustedNonNullResult(Loc, trustUnchecked(Holder,
                                                        /*Holder=*/true));
          else
            addTrustedNonNullResult(Loc, trustUnknownCallee(Loc));
        }
      }
      // The object of a call through a member pointer (`o` in `(o.*f)(x)`);
      // not the type-erased callable called.
      Pending.Object = nullptr;
      if (const auto *BO = dyn_cast<BinaryOperator>(
              Call->getCallee()->IgnoreParenImpCasts());
          BO && BO->isPtrMemOp())
        Pending.Object = BO->getLHS();
    } else if (!Callee->isDefined()) {
      Pending.Unknown = true;
      addVariadicArguments(Call, *Signature, Pending.Args);
      noteNoEscape(*Signature, Pending.Args);
      // The non-null result its declaration declares is listed as trusted
      // (the whole-program step drops it if the definition charges its
      // returns for it, FunctionDefinition::NonNullReturn).
      if (declaresNonNullResult(Call))
        addTrustedNonNullResult(Loc,
                                trustUnchecked(Signature, /*Holder=*/false));
    }
    // A call of a function that exports nothing, and may do nothing with its
    // arguments that is charged, does not matter.
    if (Kind != CallKind::Indirect && Kind != CallKind::Virtual &&
        !mayExport(Callee) && !passesUnknown(Pending))
      return;
    addCallSite(Kind, Callee, Loc, std::move(Pending));
  }

  /// Adds the obligation, at \p Loc, that lists the declaration \p Trusted
  /// of code the link unit does not have as trusted for saying the result
  /// of a call is non-null (UnsafetyScoreModel.md, Annotations). The result is
  /// trusted as any value declared non-null; the obligation, discharged, only
  /// makes the trust visible.
  void addTrustedNonNullResult(SourceLocation Loc,
                               std::optional<EntityId> Trusted) {
    if (Trusted &&
        add(ObligationCategory::Null, Loc, Mechanism::UncheckedAnnotation))
      Out.Obligations.back().Trusts = Trusted;
  }

  /// \returns whether the result of \p Call is an object pointer its
  /// callee's declaration (or type) says is non-null (isDeclaredNonNull).
  static bool declaresNonNullResult(const CallExpr *Call) {
    return Call->getType()->isObjectPointerType() && isDeclaredNonNull(Call);
  }

  /// \returns the arguments of the indirect call \p Call, matched with the
  /// parameters of the type of its callee (variadic ones with their own
  /// type).
  llvm::SmallVector<PendingArgument, 4>
  getPendingIndirectArguments(const CallExpr *Call) const {
    llvm::SmallVector<PendingArgument, 4> Args;
    const FunctionProtoType *Proto = getCalleePrototype(Call);
    for (auto [I, Arg] : llvm::enumerate(Call->arguments()))
      Args.push_back({Arg, static_cast<unsigned>(I),
                      Proto && I < Proto->getNumParams()
                          ? Proto->getParamType(I)
                          : Arg->getType()});
    return Args;
  }

  /// Adds to \p Args the variadic arguments of the call \p Call of
  /// \p Callee, each for the position it has, with its own type, as a
  /// callee that is not known is charged them.
  static void
  addVariadicArguments(const Expr *Call, const FunctionDecl &Callee,
                       llvm::SmallVectorImpl<PendingArgument> &Args) {
    if (!Callee.isVariadic())
      return;
    lifetimes::FunctionCallInfo Info(Call);
    unsigned First =
        isa<CallExpr>(Call) && lifetimes::hasImplicitObjectArg(Callee);
    for (unsigned I = First + Callee.getNumParams(); I < Info.Args.size(); ++I)
      Args.push_back({Info.Args[I], I - First, Info.Args[I]->getType()});
  }

  /// \returns whether a callee that may not be known may do anything with
  /// what the call \p Call passes that only the caller can make safe.
  bool passesUnknown(const PendingCall &Call) {
    if (!Call.Unknown)
      return false;
    if (Call.Object || isa<CXXConstructExpr>(Call.Call))
      return true;
    return llvm::any_of(Call.Args, [&](const PendingArgument &A) {
      return getUnknownArgument(A.Arg, A.ParamType).has_value();
    });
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

  /// \returns the constructor \p Construct calls with its arguments: an
  /// inheriting constructor passes them on to the one it inherits, which may
  /// be of a system header, or implicit.
  static const CXXConstructorDecl *
  getConstructorCalled(const CXXConstructExpr *Construct) {
    const CXXConstructorDecl *Ctor = Construct->getConstructor();
    while (Ctor && Ctor->isInheritingConstructor())
      Ctor = Ctor->getInheritedConstructor().getConstructor();
    return Ctor;
  }

  /// Records the construction \p Construct, as addCall records a call.
  void addConstruction(const CXXConstructExpr *Construct) {
    const CXXConstructorDecl *Ctor = getConstructorCalled(Construct);
    if (!Ctor)
      return;
    if (System.isSystem(Ctor)) {
      addSystemCall(
          llvm::ArrayRef(Construct->getArgs(), Construct->getNumArgs()));
      return;
    }
    if (Ctor->isImplicit()) {
      // An implicit constructor has no summary: its calls are made here.
      std::optional<unsigned> Ordinal;
      if (!Ctor->isTrivial())
        addImplicitConstructorCalls(
            Ctor, Construct, 0,
            Ctor->isCopyOrMoveConstructor() ? Construct->getArg(0) : nullptr,
            Ordinal);
      return;
    }
    if (Ctor->isTrivial())
      return;
    PendingCall Pending;
    Pending.Call = Construct;
    Pending.Args = getArguments(Construct, *Ctor);
    Pending.ConstructsThis = ThisConstructions.contains(Construct);
    Pending.Constructs = Construct;
    if (!Ctor->isDefined() && !Construct->isInstantiationDependent()) {
      Pending.Unknown = true;
      addVariadicArguments(Construct, *Ctor, Pending.Args);
      noteNoEscape(*Ctor, Pending.Args);
    }
    if (!mayExport(Ctor) && !passesUnknown(Pending))
      return;
    addCallSite(CallKind::Direct, Ctor, Construct->getExprLoc(),
                std::move(Pending));
  }

  /// Records at the construction \p Outer the constructions the initializers
  /// of the implicit constructor \p Ctor make (of the bases and members of
  /// the object \p Outer constructs), but not those of default member
  /// initializers, which are the class's. What they are given is not known
  /// here, but for a copy (or move) constructor copying the bases and members
  /// of \p Source (the object it copies) with theirs: each is given a part
  /// of \p Source. They are one call, of one object and one argument: they
  /// share the \p Ordinal of the first, so that the whole-program step
  /// charges them as one (at most one obligation of a category for the
  /// object, and for the argument, however many parts hold pointers).
  void addImplicitConstructorCalls(const CXXConstructorDecl *Ctor,
                                   const CXXConstructExpr *Outer,
                                   unsigned Depth, const Expr *Source,
                                   std::optional<unsigned> &Ordinal) {
    if (Depth > 8)
      return;
    SourceLocation Loc = Outer->getExprLoc();
    for (const CXXCtorInitializer *Init : Ctor->inits()) {
      llvm::SmallVector<const Stmt *, 4> Worklist{Init->getInit()};
      while (!Worklist.empty()) {
        const Stmt *S = Worklist.pop_back_val();
        if (!S || isa<CXXDefaultInitExpr, LambdaExpr>(S))
          continue;
        if (const auto *Construct = dyn_cast<CXXConstructExpr>(S)) {
          // A system constructor is modeled as a system function only.
          const CXXConstructorDecl *Inner = Construct->getConstructor();
          bool Copies = Source && Inner && Inner->isCopyOrMoveConstructor();
          if (!Inner || System.isSystem(Inner)) {
            // Nothing is recorded.
          } else if (Inner->isImplicit()) {
            if (!Inner->isTrivial())
              addImplicitConstructorCalls(Inner, Outer, Depth + 1,
                                          Copies ? Source : nullptr, Ordinal);
          } else if (mayExport(Inner)) {
            PendingCall Pending;
            Pending.Call = Construct;
            Pending.ConstructsThis = ThisConstructions.contains(Outer);
            Pending.Constructs = Outer;
            if (Copies)
              Pending.Args.push_back({Source, 0,
                                      Inner->getParamDecl(0)->getType(),
                                      std::nullopt, /*Part=*/true});
            addCallSite(CallKind::Direct, Inner, Loc, std::move(Pending),
                        &Ordinal);
          }
        }
        llvm::append_range(Worklist, S->children());
      }
    }
  }

  /// Records a call at \p Loc, with the ordinal \p Shared names if it is
  /// set, which it is set to otherwise.
  void addCallSite(CallKind Kind, const FunctionDecl *Callee,
                   SourceLocation Loc, PendingCall Pending,
                   std::optional<unsigned> *Shared = nullptr) {
    std::optional<EntityId> Id;
    if (Callee && !(Id = AddEntity(Callee)))
      return;
    std::optional<FileLocation> L = locate(Loc);
    if (!L)
      return;
    CallSite Site{Kind, Id, L->File, L->Line, L->Column};
    Site.Expansion = L->Expansion;
    if (Shared && *Shared)
      Site.Ordinal = **Shared;
    else
      Site.Ordinal =
          CallOrdinals[{L->File, L->Line, L->Column, L->Expansion}]++;
    if (Shared)
      *Shared = Site.Ordinal;
    Pending.Index = Out.Calls.size();
    Pending.EmittedElsewhere = EmittedElsewhere;
    Out.Calls.push_back(std::move(Site));
    PendingCalls.push_back(std::move(Pending));
  }

  /// Records what the calls of the contributor, in the body of \p FD if it
  /// is a function, know about their arguments, where they are made.
  void finishCalls(const FunctionDecl *FD, const LifetimeProofs *Proven,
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
    // Likewise, into \p A, also for a value computed from explicit
    // parameters (a field of one, what it points to), which is only computed
    // from them (CallArgument::ForwardsOpaque), from several
    // (ForwardsAlso); or, for `this`, whether it is a part of the object
    // (`&m_x`), which forwards only the escapes into it. A value that may
    // also be one of the caller's own has the call charged too
    // (ForwardsLocal).
    auto ForwardOpaquely = [&](const ParameterOrigin &From, const Expr *Arg,
                               CallArgument &A) {
      if (std::optional<unsigned> Param = Forwarded(From)) {
        A.Forwards = Param;
        A.ForwardsOpaque = *Param == ImplicitObjectParam && From.Part;
        A.ForwardsLocal = From.Local;
        return;
      }
      if (!FD || From.K != ParameterOrigin::Derived || From.Closure)
        return;
      // The explicit parameters that may carry obligations, as for an export;
      // a part from `this` is the caller's own (Local).
      ParameterOrigin Explicit = From;
      if (Explicit.Params.size() > FD->getNumParams() &&
          Explicit.Params.test(FD->getNumParams())) {
        Explicit.Params.reset(FD->getNumParams());
        Explicit.Local = true;
      }
      Explicit = getCarriers(Explicit, *FD, std::nullopt);
      const llvm::SmallBitVector &Params = Explicit.Params;
      // Several only if the argument names each (`c ? p : q`, `W(p, q)`, a
      // closure capturing them), not if a variable it names may be any of
      // them: the analysis of variables is flow-insensitive, and an
      // aggregate used with others in one expression is taken to depend on
      // all of them.
      if (Params.none() ||
          (Params.count() > 1 &&
           !llvm::all_of(Params.set_bits(),
                         [&, Named = namedParams(Arg, Origins)](unsigned I) {
                           return I < Named.size() && Named.test(I);
                         })))
        return;
      A.Forwards = Params.find_first();
      A.ForwardsAlso.assign(std::next(Params.set_bits_begin()),
                            Params.set_bits_end());
      A.ForwardsOpaque = true;
      A.ForwardsLocal = Explicit.Local;
    };
    for (const PendingCall &Call : PendingCalls) {
      CallSite &Site = Out.Calls[Call.Index];
      for (const PendingArgument &Arg : Call.Args) {
        CallArgument A{Arg.Param};
        StaticReach Reach = staticReach(Arg.Arg);
        // ARC keeps the object (or block) alive during the call. What the
        // callee stores is its own: its body is charged a store ARC does not
        // retain, which is exported.
        if (Reach == StaticReach::None && isRetainedByARC(Arg.Arg) &&
            (Arg.ParamType->isObjCObjectPointerType() ||
             Arg.ParamType->isBlockPointerType())) {
          A.Lifetime = Mechanism::ObjCArc;
        } else if ((isPointerLike(Arg.ParamType) ||
                    Arg.ParamType->isReferenceType()) &&
                   Pointers.isGcManaged(Arg.Arg->IgnoreParenImpCasts())) {
          // The collector keeps the object alive during the call, whatever
          // the parameter's type (`const void *`, a reference to the pointer
          // as for any pointer-like parameter).
          A.Lifetime = Mechanism::GcManaged;
        } else if (isPointerLike(Arg.ParamType)) {
          if (isDataPointerType(Arg.ParamType) && Reach != StaticReach::None) {
            A.Lifetime = Mechanism::StaticStorage;
          } else if (Proven && Proven->BorrowedArguments.contains(Arg.Arg)) {
            A.Lifetime = Mechanism::WebKitBorrow;
          } else {
            if (Proven && Proven->Arguments.contains(Arg.Arg))
              A.Lifetime = Mechanism::LifetimeSafety;
            // WebKit's checkers decide even where the callee's analysis does
            // not vouch for it (FunctionDefinition::LifetimeVouched), which
            // the lifetime safety credit needs.
            if (isDataPointerType(Arg.ParamType))
              decideByWebKit(FD, Call, Arg, A);
          }
        } else if (Arg.ParamType->isReferenceType() &&
                   !isViewType(Arg.ParamType.getNonReferenceType())) {
          // An object a reference designates, as a pointer (`Ref(T &)`).
          decideByWebKit(FD, Call, Arg, A);
        } else if (isViewType(Arg.ParamType)) {
          // What a view of static storage views is alive and outlives
          // anything.
          if (Reach != StaticReach::None)
            A.Lifetime = A.Escape = Mechanism::StaticStorage;
          else if (Proven && Proven->BorrowedArguments.contains(Arg.Arg))
            A.Lifetime = Mechanism::WebKitBorrow;
          else if (Proven && Proven->Arguments.contains(Arg.Arg))
            A.Lifetime = Mechanism::LifetimeSafety;
        }
        // What an object of an owner class keeps alive (`f(o.m_ptr)`,
        // `f(s.impl())`, `g(*r)`) is alive during the call, the object being
        // alive (trustOwnerOf): the owner's invariant decides, whatever the
        // callee. What proves it otherwise is preferred.
        if (A.Lifetime == Mechanism::None && !Call.EmittedElsewhere) {
          bool Value =
              isPointerLike(Arg.ParamType) || isViewType(Arg.ParamType);
          bool Object = !Value && Arg.ParamType->isReferenceType() &&
                        !isViewType(Arg.ParamType.getNonReferenceType());
          if (Value || Object)
            if ((A.Owner = trustOwnerOf(Arg.Arg, Object))) {
              A.Lifetime = Mechanism::OwnerInvariant;
              A.Conditional.clear();
            }
        }
        // An object pointer passed, or an object a reference designates,
        // that outlives any storage decides the callee's escapes of it; a
        // pointer a reference designates may change.
        if (isDataPointerType(Arg.ParamType)
                ? Reach != StaticReach::None
                : Arg.ParamType->isReferenceType() &&
                      !Arg.ParamType.getNonReferenceType()->isPointerType() &&
                      !staticStorageOf(Arg.Arg, ValueLevel::Object).isNull())
          A.Escape = Mechanism::StaticStorage;
        // Nothing reached through it, at any level, ends or is freed: what
        // the callee exports opaquely about it (what it loads through it, or
        // through the fields of an object of class type) is decided too.
        if (Reach == StaticReach::All)
          A.Opaque = Mechanism::StaticStorage;
        // An object of the caller's own that the callee may store into
        // through a reference or a pointer to it (by calling a method that
        // stores into its `this`) decides the Into exports for it.
        if (QualType Pointee = Arg.ParamType->isReferenceType()
                                   ? Arg.ParamType.getNonReferenceType()
                                   : Arg.ParamType->getPointeeType();
            !Pointee.isNull() && Pointee->isRecordType() &&
            !Pointee.isConstQualified() &&
            (Arg.ParamType->isReferenceType()
                 ? classifyStorage(Arg.Arg)
                 : classifyPointee(Arg.Arg)) == StoreTarget::Own)
          A.Into = Mechanism::OwnStorage;
        // What a static storage wrapper (or an immediate function) passes on
        // is its own doing, charged once in it (see exportObligations).
        if (mayCarry(Arg.ParamType, Ctx) &&
            !(FD &&
              (FD->isConsteval() || Pointers.isStaticStorageWrapper(FD)))) {
          ParameterOrigin From = traceArgument(Arg, Origins);
          if (Arg.Part)
            From.downgrade();
          ForwardOpaquely(From, Arg.Arg, A);
          A.ForwardsView =
              A.Forwards && *A.Forwards != ImplicitObjectParam &&
              Pointers.knowsExtent(FD->getParamDecl(*A.Forwards)->getType());
        }
        // What proves an escape harmless is preferred to an annotation.
        if (Call.Unknown)
          if ((A.IfUnknown = getUnknownArgument(Arg.Arg, Arg.ParamType)) &&
              A.Escape == Mechanism::None)
            A.NoEscape = Arg.NoEscape;
        if (A.Lifetime != Mechanism::None || !A.Conditional.empty() ||
            A.Escape != Mechanism::None || A.Opaque != Mechanism::None ||
            A.Into != Mechanism::None || A.Forwards || A.IfUnknown)
          Site.Arguments.push_back(std::move(A));
      }
      // The object a method is called on, or a constructor constructs, is
      // only recorded when it is the caller's own `this` (or the object a
      // pointer parameter points to, a reference parameter designates), or
      // storage of the caller's own (a local variable, a temporary; not a
      // variable of static storage duration, nor what `new` allocates).
      // A callee that may not be known may store the object's address.
      std::optional<unsigned> Object;
      bool ObjectPart = false;
      bool ObjectLocal = false;
      bool IntoOwn = false;
      bool Static = false;
      if (Call.ConstructsThis && FD && exportsForObject(FD)) {
        Object = ImplicitObjectParam;
      } else if (Call.Object) {
        // A view's value is what it views (ParameterOrigin::Exact): a view
        // passed by value forwards what its accessors access, as the
        // caller's own object does (`(*this)[i]`).
        bool Pointer = Call.Object->getType()->isPointerType();
        ParameterOrigin From = Pointer ? Origins.trace(Call.Object)
                                       : Origins.traceObject(Call.Object);
        if (!Pointer && isViewType(Call.Object->getType()) &&
            !(FD && From.K == ParameterOrigin::Exact && !From.Part &&
              getParam(From, *FD) == ImplicitObjectParam))
          From = Origins.trace(Call.Object);
        Object = Forwarded(From);
        ObjectLocal = Object && From.Local;
        // What an accessor of a view accesses through the caller's own
        // object is only the caller's callers' to decide if the caller is
        // one too: another method may have changed what the object views.
        ObjectPart =
            Object == ImplicitObjectParam &&
            (From.Part || (Call.AccessesThroughObject && !isViewAccessor(FD)));
        IntoOwn = Call.StoresIntoObject &&
                  (Pointer ? classifyPointee(Call.Object)
                           : classifyStorage(Call.Object)) == StoreTarget::Own;
        Static = Call.Unknown &&
                 !staticStorageOf(Call.Object, Pointer ? ValueLevel::Pointer
                                                       : ValueLevel::Object)
                      .isNull();
      } else if (Call.Constructs) {
        IntoOwn = !Call.ConstructsThis &&
                  !NotOwnConstructions.contains(Call.Constructs);
        Static = Call.Unknown && StaticConstructions.contains(Call.Constructs);
      }
      bool Unknown =
          Call.Unknown && (Call.Object || isa<CXXConstructExpr>(Call.Call));
      if (Object || IntoOwn || Unknown) {
        CallArgument A{ImplicitObjectParam};
        A.Forwards = Object;
        A.ForwardsOpaque = ObjectPart;
        A.ForwardsLocal = ObjectLocal;
        if (IntoOwn)
          A.Into = Mechanism::OwnStorage;
        if (Unknown)
          A.IfUnknown = UnknownArgument::Reference;
        if (Static)
          A.Escape = Mechanism::StaticStorage;
        Site.Arguments.push_back(std::move(A));
      }
    }
  }

  /// \returns the parameters \p E names (by \p Origins' numbering):
  /// those it refers to, or the local variables it refers to have exactly,
  /// also as the captures of a closure in it.
  static llvm::SmallBitVector namedParams(const Expr *E,
                                          const ParameterOrigins &Origins) {
    llvm::SmallBitVector Named;
    llvm::SmallVector<const Stmt *, 8> Worklist{E};
    while (!Worklist.empty()) {
      const Stmt *S = Worklist.pop_back_val();
      if (!S)
        continue;
      if (const auto *L = dyn_cast<LambdaExpr>(S)) {
        llvm::append_range(Worklist, L->capture_inits());
        continue;
      }
      if (const auto *DRE = dyn_cast<DeclRefExpr>(S);
          DRE && isa<VarDecl>(DRE->getDecl())) {
        ParameterOrigin O =
            DRE->getType()->isReferenceType() || !DRE->getType()->isRecordType()
                ? Origins.trace(DRE)
                : Origins.traceObject(DRE);
        if (std::optional<unsigned> P = O.getParam();
            P && O.K == ParameterOrigin::Exact) {
          if (Named.size() <= *P)
            Named.resize(*P + 1);
          Named.set(*P);
        } else if (const auto *PVD = dyn_cast<ParmVarDecl>(DRE->getDecl())) {
          unsigned I = PVD->getFunctionScopeIndex();
          if (Named.size() <= I)
            Named.resize(I + 1);
          Named.set(I);
        }
      }
      llvm::append_range(Worklist, S->children());
    }
    return Named;
  }

  /// Records in \p A what WebKit's rules decide about the argument \p Arg of
  /// \p Call in the body of \p FD: what the checkers would accept, and the
  /// argument of a guardian function of the extraction configuration
  /// (`protect(p)`), which the guardian it returns protects.
  void decideByWebKit(const FunctionDecl *FD, const PendingCall &Call,
                      const PendingArgument &Arg, CallArgument &A) {
    // The checkers do not visit the member copies of an implicit copy
    // constructor (PendingArgument::Part).
    if (!FD || Call.EmittedElsewhere || Arg.Part)
      return;
    const auto *CE = dyn_cast<CallExpr>(Call.Call);
    SaferCpp.decideArgument(*FD, Call.Call, Arg.Arg, Arg.ParamType, A,
                            /*Configured=*/CE &&
                                Pointers.isGuardian(CE->getDirectCallee()));
  }

  /// How much of what a value holds is static storage (StaticStorage).
  enum class StaticReach {
    None,
    /// Every pointer it holds is null or points to static storage.
    Pointers,
    /// And what they point to holds no pointers (a string literal): nothing
    /// reached through it, at any level, ends.
    All,
  };

  /// \returns how much of what the value (or, for a glvalue, the object) of
  /// \p E holds is static storage: null, a pointer to (or array of) static
  /// storage, a view of the library constructed from one, the result of an
  /// immediate invocation (a `consteval` function or literal operator, whose
  /// result can only point to static storage), or what a static storage
  /// wrapper of the extraction configuration (a literal operator,
  /// `unsafeSpan`) makes of what its first argument (or object) points into;
  /// seen through copies.
  StaticReach staticReach(const Expr *E, unsigned Depth = 0) const {
    if (!E || Depth > 8)
      return StaticReach::None;
    while (true) {
      E = E->IgnoreParens();
      if (const auto *CE = dyn_cast<ConstantExpr>(E);
          CE && CE->isImmediateInvocation())
        return immediateReach(CE->getType());
      if (const auto *Default = dyn_cast<CXXDefaultArgExpr>(E))
        E = Default->getExpr();
      else if (const auto *FE = dyn_cast<FullExpr>(E))
        E = FE->getSubExpr();
      else if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E))
        E = MTE->getSubExpr();
      else if (const auto *BTE = dyn_cast<CXXBindTemporaryExpr>(E))
        E = BTE->getSubExpr();
      else if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E);
               ICE && (ICE->getCastKind() == CK_NoOp ||
                       ICE->getCastKind() == CK_ConstructorConversion ||
                       ICE->getCastKind() == CK_UserDefinedConversion))
        E = ICE->getSubExpr();
      else if (const auto *Copy = dyn_cast<CXXConstructExpr>(E);
               Copy && Copy->getNumArgs() >= 1 &&
               Copy->getConstructor()->isCopyOrMoveConstructor())
        E = Copy->getArg(0);
      else
        break;
    }
    // What it points to (or is), if that is static storage: the object
    // before it is viewed as bytes or as a base (`&g` given for a `void *`).
    QualType T = E->getType();
    if (E->isNullPointerConstant(Ctx, Expr::NPC_ValueDependentIsNotNull))
      return StaticReach::All;
    StaticReach R = staticReachOf(E, T, Depth);
    // An object of a static storage type of the configuration, or what is
    // obtained from one, as an immediate invocation's result, unless what
    // made it says more (`"abc"_s` of a wrapper holds no pointers).
    if (R != StaticReach::All && Pointers.isFromStaticStorageType(E))
      return std::max(R, immediateReach(T));
    return R;
  }

  /// staticReach of \p E, of type \p T, seen through copies, but for what the
  /// configuration's static storage types hold.
  StaticReach staticReachOf(const Expr *E, QualType T, unsigned Depth) const {
    QualType Static;
    if (isDataPointerType(T))
      Static = staticStorageOf(E, ValueLevel::Pointer);
    else if (Ctx.getAsArrayType(T) && E->isGLValue())
      Static = staticStorageOf(E, ValueLevel::Object);
    if (!Static.isNull())
      return Holders.holds(Static) ? StaticReach::Pointers : StaticReach::All;
    // What a wrapper makes of the static storage \p Source points into.
    auto Wrapped = [&](const FunctionDecl *Wrapper, const Expr *Source) {
      if (!Pointers.isStaticStorageWrapper(Wrapper))
        return StaticReach::None;
      // A literal operator is given a string literal (or nothing, for a
      // template).
      return isa<UserDefinedLiteral>(E) ? StaticReach::All
                                        : staticReach(Source, Depth + 1);
    };
    if (const auto *UDL = dyn_cast<UserDefinedLiteral>(E)) {
      if (UDL->getLiteralOperatorKind() != UserDefinedLiteral::LOK_String &&
          UDL->getLiteralOperatorKind() != UserDefinedLiteral::LOK_Template)
        return StaticReach::None;
      const FunctionDecl *Op = UDL->getDirectCallee();
      if (Op && Op->isConsteval())
        return immediateReach(UDL->getType());
      return Wrapped(Op, nullptr);
    }
    if (const auto *Member = dyn_cast<CXXMemberCallExpr>(E))
      return Wrapped(Member->getDirectCallee(),
                     Member->getImplicitObjectArgument());
    if (const auto *Call = dyn_cast<CallExpr>(E); Call && Call->getNumArgs())
      return Wrapped(Call->getDirectCallee(), Call->getArg(0));
    if (const auto *Construct = dyn_cast<CXXConstructExpr>(E);
        Construct && Construct->getNumArgs()) {
      StaticReach R =
          Wrapped(Construct->getConstructor(), Construct->getArg(0));
      if (R != StaticReach::None || !isViewType(Construct->getType()))
        return R;
      // The views of the library view what they are constructed from.
      const CXXConstructorDecl *Ctor = Construct->getConstructor();
      if (Ctor->getParent()->isInStdNamespace() && System.isSystem(Ctor))
        return staticReach(Construct->getArg(0), Depth + 1);
    }
    return StaticReach::None;
  }

  /// \returns how much of what an immediate invocation gives, of type \p T,
  /// is static storage: its pointers (the pointers of a constant expression
  /// are null or point to objects of static storage duration), and what they
  /// point to too if no pointer in \p T points to a type holding pointers
  /// (those may point to objects the program changes).
  StaticReach immediateReach(QualType T) const {
    return pointeesHoldNoPointers(T, 0) ? StaticReach::All
                                        : StaticReach::Pointers;
  }

  /// \returns whether what the pointers a value of type \p T holds (in its
  /// elements, fields and bases) point to holds no pointers.
  bool pointeesHoldNoPointers(QualType T, unsigned Depth) const {
    if (T.isNull() || T->isDependentType() || Depth > 8)
      return false;
    T = T.getCanonicalType();
    // What a `void *` points to may be anything (a constant expression
    // cannot reinterpret a pointer otherwise).
    if (T->isReferenceType() || T->isAnyPointerType() ||
        T->isBlockPointerType())
      return !Holders.holds(T->getPointeeType()) &&
             !T->getPointeeType()->isVoidType();
    while (const ArrayType *AT = T->getAsArrayTypeUnsafe())
      T = AT->getElementType().getCanonicalType();
    if (!Holders.holds(T))
      return true;
    const auto *RD = T->getAsCXXRecordDecl();
    const CXXRecordDecl *Def = RD ? RD->getDefinition() : nullptr;
    if (!Def || lifetimes::isGslPointerType(T) || ownsWhatItPointsTo(Def) ||
        lifetimes::isStdCallableWrapperType(Def))
      return false;
    return !anyFieldOrBaseType(*Def, [&](QualType Member) {
      return !pointeesHoldNoPointers(Member, Depth + 1);
    });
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

  /// Adds the Lifetime obligation of a use of a dangling or invalidated
  /// borrow the lifetime safety analysis reports, charged in the body (model:
  /// Invalidation), which records which it is. An invalidation by a call of
  /// a function declared `NODELETE` trusts it, unchecked. A use of a
  /// pointer to (or reference designating) an object the collector keeps
  /// alive is discharged: what the borrow's end ended was not that object.
  void addReported(const LifetimeProofs::Report &R) {
    // The analysis reports the access (`c->x`), or the pointer used.
    const Expr *Used = R.Used ? R.Used->IgnoreParenImpCasts() : nullptr;
    if (const auto *ME = dyn_cast_or_null<MemberExpr>(Used))
      Used = ME->getBase();
    else if (const auto *UO = dyn_cast_or_null<UnaryOperator>(Used);
             UO && UO->getOpcode() == UO_Deref)
      Used = UO->getSubExpr();
    else if (const auto *ASE = dyn_cast_or_null<ArraySubscriptExpr>(Used))
      Used = ASE->getBase();
    // A pointer to a cell loaded from storage the borrow may be of (through
    // a reference to a vector's element) is not the collector's to keep:
    // only one a variable of its own holds, or a value computed.
    if (Used)
      Used = Used->IgnoreParenImpCasts();
    if (Used && Used->isGLValue() && Used->getType()->isPointerType()) {
      const auto *DRE = dyn_cast<DeclRefExpr>(Used);
      const auto *VD = DRE ? dyn_cast<VarDecl>(DRE->getDecl()) : nullptr;
      if (!VD || VD->getType()->isReferenceType())
        Used = nullptr;
    }
    bool Collected = Used && Pointers.isGcManaged(Used);
    std::optional<EntityId> NoDelete =
        R.NoDelete && !Collected ? trustUnchecked(R.NoDelete, /*Holder=*/false)
                                 : std::nullopt;
    if (add(ObligationCategory::Lifetime, R.Loc,
            Collected  ? Mechanism::GcManaged
            : NoDelete ? Mechanism::UncheckedAnnotation
                       : Mechanism::None)) {
      Out.Obligations.back().Trusts = NoDelete;
      Out.Obligations.back().Reported =
          R.Invalidated ? ReportedUse::Invalidated : ReportedUse::Dangling;
    }
  }

  /// Adds the obligations of \p Site dereferencing \p Pointer. \p Trapped
  /// is whether the null sanitizer stops the program if it is null. A pointer
  /// declared non-null has no Null obligation here: it was charged where it
  /// became non-null.
  void addDereference(const Expr *Site, const Expr *Pointer, SourceLocation Loc,
                      bool Trapped) {
    bool Owned = !isa<ArraySubscriptExpr>(Site) && isOwnedPointer(Pointer);
    // What a smart pointer of the extraction configuration gives: never null,
    // or checked by it (a check that traps, as the hardened library's).
    // The obligation names the class it trusts.
    Mechanism Configured = Mechanism::None;
    auto [N, Class] = Pointers.nullnessOf(Pointer);
    if (N == SmartPointerKnowledge::Nullness::NonNull)
      Configured = Mechanism::Configured;
    else if (N == SmartPointerKnowledge::Nullness::Trapped)
      Configured = Mechanism::ConfiguredTrap;
    if (!isDeclaredNonNull(Pointer) &&
        add(ObligationCategory::Null, Loc,
            Trapped                         ? Mechanism::Sanitizer
            : Configured != Mechanism::None ? Configured
            : Owned && OwnerKeepsNonNull    ? Mechanism::OwnerInvariant
                                            : Mechanism::None)) {
      Obligation &O = Out.Obligations.back();
      if (!Trapped && Configured != Mechanism::None) {
        if (!(O.Trusts = trustConfigured(Class)))
          O.By = Mechanism::None;
      } else if (Owned && OwnerKeepsNonNull && !Trapped) {
        O.Trusts = OwnerId;
      }
      NullObligations.push_back({Site, Pointer, Out.Obligations.size() - 1});
    }
    addLifetime(Site, Pointer, Loc, Owned,
                !Owned && !isa<ArraySubscriptExpr>(Site) ? trustOwnerOf(Pointer)
                                                         : std::nullopt);
  }

  /// Adds the Lifetime obligation of \p Site using what \p Pointer points
  /// to: an Objective-C object or block ARC retains discharges it, and so
  /// does an object of a class the collector keeps alive (by the type of
  /// the pointer, however it got it); the invariant of an owner (\p Owned,
  /// or the class \p Keeper, see trustOwnerOf) does unless something else
  /// proves it.
  void addLifetime(const Expr *Site, const Expr *Pointer, SourceLocation Loc,
                   bool Owned = false,
                   std::optional<EntityId> Keeper = std::nullopt) {
    if (isRetainedByARC(Pointer)) {
      add(ObligationCategory::Lifetime, Loc, Mechanism::ObjCArc);
      return;
    }
    if (Pointers.isGcManaged(Pointer)) {
      add(ObligationCategory::Lifetime, Loc, Mechanism::GcManaged);
      return;
    }
    if (Owned)
      Keeper = OwnerId;
    if (add(ObligationCategory::Lifetime, Loc,
            Keeper ? Mechanism::OwnerInvariant : Mechanism::None)) {
      if (Keeper)
        Out.Obligations.back().Trusts = Keeper;
      // Blocks are analyzed on their own, so the analysis of the contributor
      // does not prove what they dereference.
      if (!EmittedElsewhere)
        LifetimeObligations.push_back(
            {Site, Pointer, Out.Obligations.size() - 1});
    }
  }

  /// \returns whether ARC keeps alive what the value \p E points to, an
  /// Objective-C object or a block (Mechanism::ObjCArc). Where it comes from
  /// storage ARC does not retain, the read of it is charged instead
  /// (addUnretainedUse).
  bool isRetainedByARC(const Expr *E) const {
    return Ctx.getLangOpts().ObjCAutoRefCount &&
           (E->getType()->isObjCObjectPointerType() ||
            E->getType()->isBlockPointerType());
  }

  /// Under ARC, adds the Lifetime obligation of a value ARC does not retain
  /// where it gets it: of reading `__unsafe_unretained` storage (but `self`),
  /// and of converting a C pointer to an Objective-C object or block pointer
  /// (`__bridge`, `__bridge_transfer`) about the C pointer. What it reads or
  /// converts may be gone; once it has the value, ARC retains it.
  void addUnretainedUse(const CastExpr *CE) {
    const Expr *Sub = CE->getSubExpr();
    bool Read =
        CE->getCastKind() == CK_LValueToRValue &&
        Sub->getType().getObjCLifetime() == Qualifiers::OCL_ExplicitNone &&
        !isSelf(Sub);
    bool Bridged = (CE->getCastKind() == CK_CPointerToObjCPointerCast ||
                    CE->getCastKind() == CK_AnyPointerToBlockPointerCast) &&
                   Sub->getType()->isPointerType() && !isNullPointer(Sub);
    if (!Read && !Bridged)
      return;
    if (add(ObligationCategory::Lifetime, CE->getExprLoc(), Mechanism::None) &&
        !EmittedElsewhere)
      LifetimeObligations.push_back(
          {CE, Bridged ? Sub : CE, Out.Obligations.size() - 1});
  }

  /// Adds the Lifetime obligation of the range-based for \p S iterating over
  /// a view: one, at the `:`, about the view, as one access through it (its
  /// site is the access each iteration makes, the initializer of the loop
  /// variable). Iterating over an owner (a container, an array) accesses
  /// its own elements, which is not charged.
  void addRangeAccess(const CXXForRangeStmt *S) {
    const Expr *Range = S->getRangeInit();
    if (!Range || !isViewType(Range->getType()))
      return;
    const VarDecl *Var = S->getLoopVariable();
    const Expr *Access =
        Var && Var->getInit() ? Var->getInit()->IgnoreImplicit() : Range;
    addViewAccess(Access, Range, S->getColonLoc());
  }

  /// Adds the Lifetime obligation of \p Site accessing an element through
  /// the view \p View, as a dereference of the pointer it holds has (see
  /// getAccessedView). It has no Null obligation: the Bounds obligation of
  /// accessing an empty view covers a view holding null. Through a pointer to
  /// the view (`p->front()`), nothing decides it; a view an owner's accessor
  /// returns (`s.span8()[i]`) is decided by the owner (trustOwnerOf).
  void addViewAccess(const Expr *Site, const Expr *View, SourceLocation Loc) {
    std::optional<EntityId> Keeper =
        View->getType()->isPointerType() ? std::nullopt : trustOwnerOf(View);
    if (!add(ObligationCategory::Lifetime, Loc,
             Keeper ? Mechanism::OwnerInvariant : Mechanism::None) ||
        View->getType()->isPointerType() || EmittedElsewhere)
      return;
    Out.Obligations.back().Trusts = Keeper;
    LifetimeObligations.push_back({Site, View, Out.Obligations.size() - 1});
  }

  /// \returns whether \p Pointer is the value of a pointer field that the
  /// owner class whose member function is collected declares, of the object
  /// it is called on (see Mechanism::OwnerInvariant). Code emitted elsewhere
  /// (blocks) may run once the object is gone.
  bool isOwnedPointer(const Expr *Pointer) const {
    // `u.get()` (or `u.operator->()`) is the pointer the smart pointer field
    // `u` holds.
    if (const auto *Get =
            dyn_cast<CXXMemberCallExpr>(Pointer->IgnoreParenImpCasts())) {
      const CXXMethodDecl *MD = Get->getMethodDecl();
      return MD && MD->getNumParams() == 0 &&
             ((MD->getIdentifier() && MD->getName() == "get") ||
              MD->getOverloadedOperator() == OO_Arrow) &&
             isOwnedSmartPointer(Get->getImplicitObjectArgument());
    }
    const FieldDecl *Field = getOwnField(Pointer);
    return Field && Field->getType()->isObjectPointerType();
  }

  /// \returns whether \p SmartPointer is a standard smart pointer field (one
  /// the known-non-null analysis tracks) that the owner class whose member
  /// function is collected declares, of the object it is called on.
  bool isOwnedSmartPointer(const Expr *SmartPointer) const {
    const FieldDecl *Field = getOwnField(SmartPointer);
    return Field && isTrackedSmartPointer(Field->getType());
  }

  /// \returns the field \p E designates if it is `this->m` (or `m`,
  /// `(*this).m`) for a field m the owner class whose member function is
  /// collected declares itself (see Mechanism::OwnerInvariant). Code
  /// emitted elsewhere (blocks) may run once the object is gone.
  const FieldDecl *getOwnField(const Expr *E) const {
    if (!Owner || EmittedElsewhere)
      return nullptr;
    return getFieldOfThis(E, *Owner);
  }

  /// \returns the entity of the owner class whose invariant keeps alive what
  /// the pointer (or view) value \p E points to, or, if \p Object, the
  /// object the glvalue \p E designates (Mechanism::OwnerInvariant). That is
  /// a pointer field of an object of the class, or what an accessor of the
  /// class whose object is `lifetimebound` returns (`s.impl()`, `r.get()`,
  /// `*r`, `r->`), seen through functions only returning their argument
  /// (`unwrap(o.m_ptr)`); the object must be alive (isAliveOwner). Not in
  /// code emitted elsewhere (blocks) nor in a coroutine, which may run once
  /// the object is gone.
  std::optional<EntityId> trustOwnerOf(const Expr *E, bool Object = false) {
    if (EmittedElsewhere || InCoroutine)
      return std::nullopt;
    for (unsigned Depth = 0; E && Depth < 8; ++Depth) {
      E = E->IgnoreParens();
      if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E)) {
        switch (ICE->getCastKind()) {
        case CK_LValueToRValue:
        case CK_UserDefinedConversion:
        case CK_NoOp:
        case CK_DerivedToBase:
        case CK_UncheckedDerivedToBase:
          E = ICE->getSubExpr();
          continue;
        default:
          return std::nullopt;
        }
      }
      if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E)) {
        E = MTE->getSubExpr();
        continue;
      }
      if (Object) {
        // `*p`: what p points to.
        if (const auto *UO = dyn_cast<UnaryOperator>(E);
            UO && UO->getOpcode() == UO_Deref) {
          E = UO->getSubExpr();
          Object = false;
          continue;
        }
        if (!E->isGLValue() || E->getType()->isPointerType())
          return std::nullopt;
      } else if (!E->getType()->isObjectPointerType() &&
                 !isViewType(E->getType())) {
        return std::nullopt;
      }
      if (const auto *ME = dyn_cast<MemberExpr>(E)) {
        const auto *Field = dyn_cast<FieldDecl>(ME->getMemberDecl());
        if (Object || !Field || !Field->getType()->isObjectPointerType() ||
            !isAliveOwner(ME->getBase()))
          return std::nullopt;
        return trustOwner(Field->getParent());
      }
      const auto *Call = dyn_cast<CallExpr>(E);
      if (!Call)
        return std::nullopt;
      if (const Expr *Arg = getReturnedArgument(Call)) {
        E = Arg;
        continue;
      }
      // An accessor of the class whose object is `lifetimebound`.
      const auto *MD = dyn_cast_or_null<CXXMethodDecl>(Call->getDirectCallee());
      if (!MD || !MD->isImplicitObjectMemberFunction() ||
          !lifetimes::getImplicitObjectParamLifetimeBoundAttr(MD))
        return std::nullopt;
      const Expr *Of = nullptr;
      if (const auto *MCE = dyn_cast<CXXMemberCallExpr>(Call))
        Of = MCE->getImplicitObjectArgument();
      else if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(Call);
               Op && Op->getNumArgs() >= 1)
        Of = Op->getArg(0);
      if (!Of || !isAliveOwner(Of))
        return std::nullopt;
      return trustOwner(MD->getParent());
    }
    return std::nullopt;
  }

  /// \returns the entity of \p RD if it is an owner class it trusts: one of
  /// the scored code, defined.
  std::optional<EntityId> trustOwner(const RecordDecl *R) {
    const auto *RD = dyn_cast_or_null<CXXRecordDecl>(R);
    if (!RD || !RD->hasDefinition() || !isOwnerClass(RD, Pointers) ||
        System.isSystem(RD))
      return std::nullopt;
    return AddEntity(RD);
  }

  /// \returns whether \p Base, the object (or pointer to it) of a member
  /// access or call of an owner class, is an object alive where it is used,
  /// as far as its owner invariant is concerned: a parameter (by value, or a
  /// reference, which designates an object alive during the call), a local
  /// variable (not a reference, nor captured), a temporary, what a pointer
  /// other than `this` points to (whose dereference has its own Lifetime
  /// obligation), a field of such an object, or `this` where the object is
  /// alive throughout the contributor (ThisAlive), its caller paying for it
  /// as for a reference parameter. A global may be changed by any call, and
  /// a reference from elsewhere (one a call returns, a local reference) may
  /// be dangling, which nothing charges.
  bool isAliveOwner(const Expr *Base) const {
    for (unsigned Depth = 0; Base && Depth < 8; ++Depth) {
      Base = Base->IgnoreParens();
      if (const auto *ICE = dyn_cast<ImplicitCastExpr>(Base);
          ICE && (ICE->getCastKind() == CK_NoOp ||
                  ICE->getCastKind() == CK_DerivedToBase ||
                  ICE->getCastKind() == CK_UncheckedDerivedToBase)) {
        Base = ICE->getSubExpr();
        continue;
      }
      if (const auto *UO = dyn_cast<UnaryOperator>(Base);
          UO && UO->getOpcode() == UO_Deref &&
          !Base->getType()->isPointerType())
        Base = UO->getSubExpr()->IgnoreParenImpCasts();
      if (Base->getType()->isPointerType())
        return !isThis(Base) || ThisAlive;
      if (isa<MaterializeTemporaryExpr, CXXBindTemporaryExpr,
              CXXTemporaryObjectExpr>(Base) ||
          Base->isPRValue())
        return true;
      if (const auto *DRE = dyn_cast<DeclRefExpr>(Base)) {
        const auto *V = dyn_cast<VarDecl>(DRE->getDecl());
        if (!V || DRE->refersToEnclosingVariableOrCapture())
          return false;
        return isa<ParmVarDecl>(V) ||
               (V->hasLocalStorage() && !V->getType()->isReferenceType());
      }
      const auto *ME = dyn_cast<MemberExpr>(Base);
      const auto *Field =
          ME ? dyn_cast<FieldDecl>(ME->getMemberDecl()) : nullptr;
      if (!Field || Field->getType()->isReferenceType())
        return false;
      Base = ME->getBase();
    }
    return false;
  }

  /// \returns the argument of \p Call that the function it calls only
  /// returns (`T *unwrap(T *const &p) { return p; }`), as a pointer.
  static const Expr *getReturnedArgument(const CallExpr *Call) {
    const FunctionDecl *Callee = Call->getDirectCallee();
    const FunctionDecl *Def = nullptr;
    if (const auto *MD = dyn_cast_or_null<CXXMethodDecl>(Callee);
        MD && MD->isVirtual())
      return nullptr;
    if (!Callee || !Callee->getReturnType()->isObjectPointerType() ||
        !Callee->hasBody(Def))
      return nullptr;
    const auto *Body = dyn_cast_or_null<CompoundStmt>(Def->getBody());
    const auto *Return = Body && Body->size() == 1
                             ? dyn_cast<ReturnStmt>(Body->body_front())
                             : nullptr;
    const Expr *Value = Return ? Return->getRetValue() : nullptr;
    while (Value) {
      Value = Value->IgnoreParens();
      const auto *ICE = dyn_cast<ImplicitCastExpr>(Value);
      if (!ICE ||
          !llvm::is_contained({CK_LValueToRValue, CK_NoOp, CK_DerivedToBase,
                               CK_UncheckedDerivedToBase},
                              ICE->getCastKind()))
        break;
      Value = ICE->getSubExpr();
    }
    const auto *DRE = dyn_cast_or_null<DeclRefExpr>(Value);
    const auto *Param = DRE ? dyn_cast<ParmVarDecl>(DRE->getDecl()) : nullptr;
    if (!Param || Param->getDeclContext() != Def ||
        !Param->getType().getNonReferenceType()->isObjectPointerType())
      return nullptr;
    unsigned I = Param->getFunctionScopeIndex();
    // The object of a member operator is its first argument.
    if (isa<CXXOperatorCallExpr>(Call) && isa<CXXMethodDecl>(Def) &&
        cast<CXXMethodDecl>(Def)->isImplicitObjectMemberFunction())
      ++I;
    return I < Call->getNumArgs() ? Call->getArg(I) : nullptr;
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
    // An excluded overflow pattern is not checked by -ftrapv either.
    else if (Traps.trappedByTrapv() &&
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
  /// \p Loc.
  bool trappedBy(SanitizerMask Kinds, SourceLocation Loc) const {
    return Traps.trappedBySanitizer(Kinds, Loc);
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
    uint64_t Expansion = Paths.getExpansionKey(Loc);
    Loc = SM.getFileLoc(Loc);
    if (Loc.isInvalid())
      return std::nullopt;
    auto [FID, Offset] = SM.getDecomposedLoc(Loc);
    return FileLocation{fileIndex(FID), SM.getLineNumber(FID, Offset),
                        SM.getColumnNumber(FID, Offset), Expansion};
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

  /// \returns the index of the file \p FID in getFiles(). A file included
  /// more than once has a single index, so its obligations are numbered by
  /// one ordinal sequence and stay distinct.
  unsigned fileIndex(FileID FID) {
    auto [It, Inserted] = FileIndices.try_emplace(FID, 0);
    if (!Inserted)
      return It->second;
    llvm::StringRef Path = Paths.getPath(FID);
    auto [PathIt, NewPath] = PathIndices.try_emplace(Path, Files.size());
    if (NewPath)
      Files.push_back(Path.str());
    return It->second = PathIt->second;
  }

  ASTContext &Ctx;
  const SourceManager &SM;
  TrapOracle &Traps;
  LibraryChecks &Library;
  SafeBuffersModel &SafeBuffers;
  LifetimeSafetyModel &Lifetimes;
  SaferCppModel &SaferCpp;
  /// What the extraction configuration says of the project's smart pointers.
  const SmartPointerKnowledge &Pointers;
  /// What is system code, which is not scored but modeled where it is used.
  /// Every "system header" and "system function" of the extractor means
  /// this.
  const SystemRoots &System;
  PointerHolders &Holders;
  SourcePaths &Paths;
  /// Whether the translation unit drops the aliasing rules
  /// (-fno-strict-aliasing; isUncheckedPointeeConversion).
  bool RelaxedAliasing;
  llvm::function_ref<std::optional<EntityId>(const NamedDecl *)> AddEntity;
  llvm::function_ref<std::optional<EntityId>(llvm::StringRef)> AddUnknownCallee;
  UnsafetyScoreEntitySummary &Out;
  const NamedDecl *Root = nullptr;
  /// See UnsafetyScoreEntitySummary::TrustedDeclarations: those trusted,
  /// some of which no obligation kept may trust (see finish).
  std::set<TrustedDeclaration> TrustedDeclarations;
  /// The function or block whose return statements are being traversed.
  const Decl *ReturnContext = nullptr;
  /// The owner class whose member function the current contributor is, if
  /// it trusts the class to keep its pointer fields valid
  /// (Mechanism::OwnerInvariant), and its entity.
  const CXXRecordDecl *Owner = nullptr;
  std::optional<EntityId> OwnerId;
  /// Whether \c Owner is trusted to keep its pointer fields non-null too:
  /// one annotated so (isAnnotatedOwnerClass), not one only the extraction
  /// configuration names (owner_types: `WTF::RefPtr` may hold null).
  bool OwnerKeepsNonNull = false;
  /// Whether `*this` is alive throughout the current contributor, as the
  /// object a reference parameter designates is: in a member function, not
  /// a constructor or destructor (whose fields may not be constructed yet,
  /// or be destroyed already), nor the call operator of a lambda (which may
  /// be called once the object whose `this` it captures is gone).
  bool ThisAlive = false;
  /// Whether the current contributor is a coroutine, whose parameters (a
  /// reference among them) and locals may be gone once it resumes.
  bool InCoroutine = false;
  /// The aggregate initializations (semantic forms) charged already.
  llvm::DenseSet<const Expr *> AggregateInits;
  /// The Null obligations of the current contributor: the dereference, the
  /// pointer it dereferences, and the index of the obligation in Out; or, for
  /// a conversion to a pointer declared non-null, the value converted (twice)
  /// and the index.
  std::vector<std::tuple<const Expr *, const Expr *, size_t>> NullObligations;
  /// The DivByZero obligations of the current contributor whose divisor is
  /// not a constant: the division, its divisor, and the index of the
  /// obligation in Out.
  std::vector<std::tuple<const Expr *, const Expr *, size_t>>
      DivisorObligations;
  /// The Lifetime obligations of the current contributor, likewise.
  std::vector<std::tuple<const Expr *, const Expr *, size_t>>
      LifetimeObligations;
  /// The Bounds obligations of indexing a pointer or of arithmetic on it in
  /// the current contributor: the pointer, and the index of the obligation.
  std::vector<std::pair<const Expr *, size_t>> BoundsObligations;
  /// The Cast obligations of the current contributor: what the cast
  /// converts, whether that is the object it designates (a cast to a
  /// reference), whether it is a downcast (isDowncast), and the index of the
  /// obligation.
  std::vector<std::tuple<const Expr *, bool, bool, size_t>> CastObligations;
  /// The casts an explicit cast is made of.
  llvm::DenseSet<const CastExpr *> ExplicitCastSteps;
  /// The explicit casts whose result an explicit cast converts to a type
  /// that keeps the qualifiers of their operand (or to an integer).
  llvm::DenseSet<const ExplicitCastExpr *> Requalified;
  /// The Union obligations of the current contributor: the member read (a
  /// member access, or `.*` or `->*`), and the index of the obligation.
  std::vector<std::pair<const Expr *, size_t>> UnionObligations;
  /// The obligations of the current contributor about what escapes.
  std::vector<ValueObligation> ValueObligations;
  /// The parameters of the function being exported that an Escape
  /// obligation depends on.
  llvm::SmallBitVector EscapingParams;
  /// The Escape obligations of a coroutine's parameters, which its frame
  /// keeps: the index of the obligation, the parameter, and the level.
  std::vector<std::tuple<size_t, unsigned, ValueLevel>> ParamEscapes;
  /// The constructions of objects that are not storage of the current
  /// contributor's own (noteNotOwnConstructions), and those of variables of
  /// static storage duration among them, which outlive anything.
  llvm::DenseSet<const CXXConstructExpr *> NotOwnConstructions;
  llvm::DenseSet<const CXXConstructExpr *> StaticConstructions;
  /// The union member accesses that are stored to, which do not read them
  /// (noteUnionWrite).
  llvm::DenseSet<const Expr *> UnionWrites;
  /// Whether each local variable decided is one that only holds fresh
  /// allocations or null (isFreshLocal), and an allocator of the
  /// configuration it trusts.
  llvm::DenseMap<const VarDecl *, std::pair<bool, const FunctionDecl *>>
      FreshLocals;
  /// The scan of each body a variable of isFreshLocal is a local of.
  llvm::DenseMap<const Stmt *, std::unique_ptr<FreshLocalFinder>>
      FreshLocalFinders;
  /// The constructions of the bases and members of the object the current
  /// contributor, a constructor, constructs (and of the object itself, by a
  /// delegating constructor).
  llvm::DenseSet<const CXXConstructExpr *> ThisConstructions;
  std::vector<PendingCall> PendingCalls;
  /// The expressions naming the callee of a call.
  llvm::DenseSet<const Expr *> CalleeReferences;
  /// Whether the template arguments being traversed are those of a template
  /// of the scored code (see TraverseTemplateArgumentLoc).
  bool ArgsOfScoredTemplate = false;
  /// The lambdas that are called where they are created.
  llvm::DenseSet<const LambdaExpr *> CalledAtOnce;
  std::set<EntityId> AddressTaken;
  /// The member call each dereference is the object of, if any.
  llvm::DenseMap<const Expr *, const CXXMemberCallExpr *> CallOn;
  /// How many enclosing default arguments and blocks there are.
  unsigned EmittedElsewhere = 0;
  /// Whether collect saw a declaration of the contributor yet.
  bool SawContributor = false;
  llvm::DenseMap<FileID, unsigned> FileIndices;
  /// The paths of the files the file indices of Out refer to (the entities
  /// of Out.Files once it is added).
  std::vector<std::string> Files;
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
    // After a fatal error (a header not found) Sema stops building the AST
    // and leaves parts of it without types: nothing is scored. Other errors
    // leave the rest of the translation unit to score.
    if (Ctx.getDiagnostics().hasFatalErrorOccurred())
      return;
    const SourceManager &SM = Ctx.getSourceManager();
    // The roots the compilation implies, and those the project trusts.
    std::vector<SystemRoot> Derived;
    if (const Preprocessor *PP = SummaryBuilder.getPreprocessor())
      Derived = getDefaultSystemRoots(
          PP->getHeaderSearchInfo().getHeaderSearchOpts(), SM.getFileManager());
    SystemRoots Roots(SM, std::move(Derived), getOptions().UnsafetySystemRoots);
    // A main file under a root (e.g. `-isysroot` naming the project) is not
    // scored at all: tell rather than silently score 0.
    if (SourceLocation Main = SM.getLocForStartOfFile(SM.getMainFileID());
        Roots.isSystem(Main)) {
      DiagnosticsEngine &Diags = Ctx.getDiagnostics();
      Diags.Report(Main, Diags.getCustomDiagID(
                             DiagnosticsEngine::Warning,
                             "the main file is under a system root of the "
                             "unsafety score; its code is not scored"));
    }
    // What the project says of its own library.
    std::optional<ExtractionConfig> Config;
    if (llvm::StringRef Path = getOptions().UnsafetyConfig; !Path.empty()) {
      llvm::Expected<ExtractionConfig> Loaded = ExtractionConfig::load(Path);
      if (!Loaded) {
        DiagnosticsEngine &Diags = Ctx.getDiagnostics();
        Diags.Report(Diags.getCustomDiagID(DiagnosticsEngine::Error, "%0"))
            << llvm::toString(Loaded.takeError());
        return;
      }
      Config = std::move(*Loaded);
    }
    SmartPointerKnowledge Pointers(Config ? &*Config : nullptr, &Roots);
    TrapOracle Traps(Ctx, SummaryBuilder.getCodeGenOptions());
    // Without the code generation options (the AST is not being compiled),
    // the aliasing rules apply, as they do by default.
    const CodeGenOptions *CodeGenOpts = SummaryBuilder.getCodeGenOptions();
    bool RelaxedAliasing = CodeGenOpts && CodeGenOpts->RelaxedAliasing;
    LibraryChecks Library(Ctx, Roots);
    SafeBuffersModel SafeBuffers;
    LifetimeSafetyModel Lifetimes(Ctx);
    SaferCppModel SaferCpp(Ctx);
    const SystemRoots &System = Roots;
    PointerHolders Holders(Ctx.getLangOpts().ObjCAutoRefCount);
    // What an owner class owns does not escape where an object of it is
    // stored: a standard smart pointer, an owner class of the configuration,
    // or one annotated outside system code (of whose class templates, the
    // elements may be containers', which may hold pointers).
    Holders.setOwnership([&](const CXXRecordDecl *RD) {
      using Ownership = PointerHolders::Ownership;
      if (isTrackedSmartPointer(RD))
        return Ownership::SmartPointer;
      if (!isOwnerClass(RD, Pointers))
        return Ownership::None;
      if (Pointers.kindOf(RD).Owner)
        return Ownership::Pointees;
      if (System.isSystem(RD))
        return Ownership::None;
      return isa<ClassTemplateSpecializationDecl>(RD)
                 ? Ownership::PointeesAndElements
                 : Ownership::Pointees;
    });
    SourcePaths Paths(Ctx);
    // As extractAndAddSummaries (SSAFAnalysesCommon.h; keep the two in sync),
    // but for the files each summary refers to.
    llvm::MapVector<const NamedDecl *, std::vector<const NamedDecl *>>
        Contributors;
    // System code is not the code being scored.
    findContributors(Ctx, getOptions(), Contributors,
                     /*ExtractFromSystemHeaders=*/false,
                     [&](const Decl *D) { return Roots.isSystem(D); });
    std::set<EntityName> Claimed;
    // The summaries refer to provisional entities until it is known which
    // summaries and calls are kept (see addEntities).
    std::vector<
        std::pair<EntityId, std::unique_ptr<UnsafetyScoreEntitySummary>>>
        Extracted;
    // The canonical declaration of each entity the summaries refer to, and
    // the functions defined here whose summary is empty and whose calls
    // carry nothing.
    llvm::DenseMap<EntityId, const Decl *> EntityDecls;
    llvm::DenseSet<const Decl *> EmptyDefinitions;
    // The entity of each declaration referred to: naming one builds its
    // USR, and the same callees are called by many functions.
    llvm::DenseMap<const Decl *, std::optional<EntityId>> Entities;
    auto AddEntity = [&](const NamedDecl *D) -> std::optional<EntityId> {
      auto [It, Inserted] = Entities.try_emplace(D->getCanonicalDecl());
      if (!Inserted)
        return It->second;
      std::optional<EntityName> Name = getEntityName(D);
      if (!Name)
        return std::nullopt;
      EntityId Id = addProvisional(*Name, getLinkageForDecl(D));
      EntityDecls.try_emplace(Id, D->getCanonicalDecl());
      return It->second = Id;
    };
    auto AddUnknownCallee =
        [&](llvm::StringRef USR) -> std::optional<EntityId> {
      return addProvisional(EntityName(USR.str(), "", {}),
                            EntityLinkageType::External);
    };
    auto MakeCollector =
        [&](llvm::function_ref<std::optional<EntityId>(const NamedDecl *)> AddE,
            llvm::function_ref<std::optional<EntityId>(llvm::StringRef)> AddU,
            UnsafetyScoreEntitySummary &S, ArrayRef<const NamedDecl *> Decls) {
          auto C = std::make_unique<ObligationCollector>(
              Ctx, Traps, Library, SafeBuffers, Lifetimes, SaferCpp, Pointers,
              System, Holders, Paths, RelaxedAliasing, AddE, AddU, S);
          for (const NamedDecl *D : Decls)
            C->collect(D);
          C->finish();
          return C;
        };
    // Adds the summary of the entity \p Name, unless another took it.
    auto Claim = [&](const EntityName &Name, const NamedDecl *D,
                     std::unique_ptr<UnsafetyScoreEntitySummary> Summary,
                     llvm::ArrayRef<std::string> Files, bool Warn) {
      if (!Claimed.insert(Name).second) {
        if (Warn)
          logWarningFromError(makeErrAtNode(
              Ctx, D, "dropping duplicate %s summary for entity %s",
              UnsafetyScoreEntitySummary::Name.str().c_str(),
              D->getNameAsString().c_str()));
        return;
      }
      EntityId Id = addProvisional(Name, getLinkageForDecl(D));
      for (const std::string &Path : Files)
        Summary->Files.push_back(addFileEntity(Path));
      Extracted.emplace_back(Id, std::move(Summary));
    };
    struct EmptyDefinition {
      EntityName Name;
      const NamedDecl *D;
      std::unique_ptr<UnsafetyScoreEntitySummary> Summary;
      std::vector<std::string> Files;
    };
    std::vector<EmptyDefinition> EmptyLast;
    for (const auto &[Canonical, Decls] : Contributors) {
      // Templates are skipped, but their instantiations are handled.
      if (Decls[0]->isTemplated())
        continue;
      // Nor are the declarations of a function without a body here that
      // would record nothing (most contributors).
      if (collectsNothing(Decls, Pointers)) {
#ifndef NDEBUG
        UnsafetyScoreEntitySummary Skipped;
        bool Added = false;
        auto NoEntity = [&](const NamedDecl *) -> std::optional<EntityId> {
          Added = true;
          return std::nullopt;
        };
        auto NoUnknownCallee = [&](llvm::StringRef) -> std::optional<EntityId> {
          Added = true;
          return std::nullopt;
        };
        MakeCollector(NoEntity, NoUnknownCallee, Skipped, Decls);
        assert(!Added && Skipped.empty() &&
               "collectsNothing skipped a contributor that records something");
#endif
        continue;
      }
      auto Summary = std::make_unique<UnsafetyScoreEntitySummary>();
      std::unique_ptr<ObligationCollector> Collector =
          MakeCollector(AddEntity, AddUnknownCallee, *Summary, Decls);
      // A definition is kept even if it records nothing: reports count the
      // functions the link unit scores, charged or not, and it tells the
      // whole-program step that the link unit defines the function. The calls
      // of an empty one carry nothing, and are dropped below, unless other
      // translation units may call it with arguments their unresolved calls
      // are charged for (mayExport, or variadic arguments), or see its result
      // declared non-null and list it as trusted (any object pointer: they
      // may declare it so where this one does not). Those that have a copy of
      // their own (inline functions, implicit instantiations) define it where
      // they call it.
      const auto *FD = dyn_cast<FunctionDecl>(Decls[0]);
      bool Empty = Summary->empty();
      if (Empty) {
        if (!Summary->Definition)
          continue;
        if (Summary->Definition->Vis != FunctionVisibility::External || !FD ||
            !(mayExport(FD) || FD->isVariadic() ||
              FD->getReturnType()->isObjectPointerType()))
          EmptyDefinitions.insert(Canonical);
      }
      std::optional<EntityName> Name = getEntityName(Decls[0]);
      if (!Name) {
        logWarningFromError(makeEntityNameErr(Ctx, Decls[0]));
        continue;
      }
      std::vector<std::string> Files(Collector->getFiles().begin(),
                                     Collector->getFiles().end());
      // An empty definition does not take the entity from a contributor of
      // the same name that records something: it is added last.
      if (Empty)
        EmptyLast.push_back(
            {std::move(*Name), Decls[0], std::move(Summary), std::move(Files)});
      else
        Claim(*Name, Decls[0], std::move(Summary), Files, /*Warn=*/true);
    }
    for (auto &[Name, D, Summary, Files] : EmptyLast)
      Claim(Name, D, std::move(Summary), Files, /*Warn=*/false);
    std::vector<std::pair<EntityId, UnsafetyScoreEntitySummary *>> Summaries;
    for (auto &[Id, S] : Extracted)
      Summaries.emplace_back(Id, S.get());
    dropCallsCarryingNothing(Summaries, [&](EntityId Id) {
      auto It = EntityDecls.find(Id);
      return It != EntityDecls.end() && EmptyDefinitions.contains(It->second);
    });
    // A summary this leaves empty is dropped as one found empty above (a
    // call of its function carries nothing, so none is left), but a
    // definition's.
    llvm::erase_if(Extracted, [&](const auto &Entry) {
      return Entry.second->empty() && !Entry.second->Definition;
    });
    addEntities(Extracted);
    for (auto &[Id, S] : Extracted)
      SummaryBuilder.addSummary(Id, std::move(S));
    // What the translation unit records once, even if it has no contributor
    // (all its code may be system code).
    auto Marker = std::make_unique<UnsafetyScoreEntitySummary>();
    Marker->TranslationUnit.emplace();
    llvm::append_range(Marker->TranslationUnit->SystemRoots, Roots.roots());
    Marker->TranslationUnit->SignedOverflowDefined =
        Ctx.getLangOpts().isSignedOverflowDefined();
    Marker->TranslationUnit->RelaxedAliasing = RelaxedAliasing;
    if (Config)
      Marker->TranslationUnit->ExtractionConfig = Config->Fingerprint;
    SummaryBuilder.addSummary(
        SummaryBuilder.addEntity(EntityName(TranslationUnitMarkerUSR, "", {}),
                                 EntityLinkageType::Internal),
        std::move(Marker));
  }

  /// \returns the provisional entity named \p Name, adding it the first time.
  EntityId addProvisional(const EntityName &Name, EntityLinkageType Linkage) {
    EntityId Id = Provisional.getId(Name);
    if (ProvisionalIndices.try_emplace(Id, ProvisionalEntities.size()).second)
      ProvisionalEntities.push_back({Id, Name, Linkage});
    return Id;
  }

  /// \returns the provisional entity of the file \p Path
  /// (FileEntityUSRPrefix), whose summary addEntities adds if a summary kept
  /// refers to it.
  EntityId addFileEntity(const std::string &Path) {
    if (auto It = FileEntities.find(Path); It != FileEntities.end())
      return It->second;
    EntityId Id = addProvisional(EntityName(getFileEntityUSR(Path), "", {}),
                                 EntityLinkageType::External);
    FileEntities.emplace(Path, Id);
    // Another path with the same hash already has the entity.
    if (!FilePaths.try_emplace(Id, Path).second)
      llvm::reportFatalUsageError(llvm::Twine("UnsafetyScore: the files '") +
                                  Path + "' and another have the same hash");
    return Id;
  }

  /// Adds the provisional entities \p Summaries (their own and those they
  /// refer to) to the summary builder, in the order they were first referred
  /// to, and makes the summaries refer to those, adding the summaries of the
  /// files. Only those the summaries kept refer to are added, rather than the
  /// callees of the calls dropped and the functions whose summaries are.
  void
  addEntities(std::vector<
              std::pair<EntityId, std::unique_ptr<UnsafetyScoreEntitySummary>>>
                  &Summaries) {
    auto ForEachId = [](UnsafetyScoreEntitySummary &S,
                        llvm::function_ref<void(EntityId &)> F) {
      llvm::for_each(S.Files, F);
      llvm::for_each(S.AddressTaken, F);
      for (Obligation &O : S.Obligations)
        if (O.Trusts)
          F(*O.Trusts);
      for (CallSite &C : S.Calls) {
        if (C.Callee)
          F(*C.Callee);
        for (CallArgument &A : C.Arguments) {
          if (A.NoEscape)
            F(*A.NoEscape);
          if (A.Owner)
            F(*A.Owner);
        }
      }
      for (TrustedDeclaration &T : S.TrustedDeclarations)
        F(T.Decl);
    };
    std::vector<bool> Used(ProvisionalEntities.size());
    auto Use = [&](EntityId &Id) { Used[ProvisionalIndices.at(Id)] = true; };
    for (auto &[Id, S] : Summaries) {
      Use(Id);
      ForEachId(*S, Use);
    }
    llvm::DenseMap<EntityId, EntityId> Ids;
    for (auto [I, P] : llvm::enumerate(ProvisionalEntities)) {
      if (!Used[I])
        continue;
      EntityId Id = SummaryBuilder.addEntity(P.Name, P.Linkage);
      Ids.try_emplace(P.Id, Id);
      if (auto It = FilePaths.find(P.Id); It != FilePaths.end()) {
        auto File = std::make_unique<UnsafetyScoreEntitySummary>();
        File->FilePath = It->second;
        SummaryBuilder.addSummary(Id, std::move(File));
      }
    }
    auto Rename = [&](EntityId &Id) { Id = Ids.at(Id); };
    for (auto &[Id, S] : Summaries) {
      Rename(Id);
      ForEachId(*S, Rename);
      // An entity may have had its id already (another extractor).
      llvm::sort(S->AddressTaken);
      llvm::sort(S->TrustedDeclarations);
    }
  }

  /// The entities the summaries refer to before addEntities, in the order
  /// they were added.
  struct ProvisionalEntity {
    EntityId Id;
    EntityName Name;
    EntityLinkageType Linkage;
  };
  EntityIdTable Provisional;
  std::vector<ProvisionalEntity> ProvisionalEntities;
  llvm::DenseMap<EntityId, unsigned> ProvisionalIndices;
  std::map<std::string, EntityId> FileEntities;
  llvm::DenseMap<EntityId, std::string> FilePaths;
};

} // namespace

static TUSummaryExtractorRegistry::Add<UnsafetyScoreExtractor>
    RegisterExtractor(UnsafetyScoreEntitySummary::Name,
                      "Extract operations that may have undefined behavior");

namespace clang::ssaf {
// NOLINTNEXTLINE(misc-use-internal-linkage)
volatile int UnsafetyScoreExtractorAnchorSource = 0;
} // namespace clang::ssaf
