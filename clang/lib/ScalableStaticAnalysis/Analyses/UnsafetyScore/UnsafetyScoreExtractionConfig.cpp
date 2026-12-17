//===- UnsafetyScoreExtractionConfig.cpp ----------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreExtractionConfig.h"
#include "UnsafetyScoreSystem.h"
#include "UnsafetyScoreUtils.h"
#include "clang/AST/Attr.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/ExprCXX.h"
#include "clang/Analysis/Analyses/LifetimeSafety/LifetimeAnnotations.h"
#include "clang/Basic/Builtins.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/SourceMgr.h"
#include "llvm/Support/YAMLTraits.h"

using namespace clang;
using namespace ssaf;

namespace {
struct RawExtractionConfig {
  unsigned Version = 0;
  ExtractionConfig C;
};
} // namespace

namespace llvm::yaml {
template <> struct MappingTraits<RawExtractionConfig> {
  static void mapping(IO &IO, RawExtractionConfig &R) {
    IO.mapRequired("version", R.Version);
    IO.mapOptional("never_null_pointers", R.C.NeverNull);
    IO.mapOptional("trapped_pointers", R.C.Trapped);
    IO.mapOptional("nullable_pointers", R.C.Nullable);
    IO.mapOptional("guardians", R.C.Guardians);
    IO.mapOptional("pointer_accessors", R.C.PointerAccessors);
    IO.mapOptional("static_storage_wrappers", R.C.StaticStorageWrappers);
    IO.mapOptional("allocators", R.C.Allocators);
    IO.mapOptional("boundary_functions", R.C.BoundaryFunctions);
    IO.mapOptional("extent_views", R.C.ExtentViews);
    IO.mapOptional("callable_wrappers", R.C.CallableWrappers);
    IO.mapOptional("gc_managed_types", R.C.GcManagedTypes);
    IO.mapOptional("static_storage_types", R.C.StaticStorageTypes);
    IO.mapOptional("owner_types", R.C.OwnerTypes);
  }
};
} // namespace llvm::yaml

llvm::Expected<ExtractionConfig> ExtractionConfig::parse(llvm::StringRef Text,
                                                         llvm::StringRef Path) {
  std::string Errors;
  auto Handler = [](const llvm::SMDiagnostic &D, void *Context) {
    llvm::raw_string_ostream OS(*static_cast<std::string *>(Context));
    D.print(nullptr, OS, /*ShowColors=*/false);
  };
  RawExtractionConfig Raw;
  llvm::yaml::Input In(llvm::MemoryBufferRef(Text, Path), nullptr, Handler,
                       &Errors);
  In >> Raw;
  if (In.error())
    return llvm::createStringError(
        "invalid unsafety score extraction configuration:\n%s",
        llvm::StringRef(Errors).rtrim().str().c_str());
  if (Raw.Version != 1)
    return llvm::createStringError(
        "%s: unsupported unsafety score extraction configuration version %u "
        "(expected 1)",
        Path.str().c_str(), Raw.Version);
  ExtractionConfig C = std::move(Raw.C);
  for (const std::string &P : C.BoundaryFunctions) {
    llvm::Expected<llvm::GlobPattern> Pattern = llvm::GlobPattern::create(P);
    if (!Pattern)
      return llvm::createStringError(
          "%s: invalid boundary_functions pattern '%s': %s", Path.str().c_str(),
          P.c_str(), llvm::toString(Pattern.takeError()).c_str());
    C.BoundaryPatterns.push_back(std::move(*Pattern));
  }
  C.Fingerprint =
      llvm::toHex(llvm::SHA256::hash(llvm::arrayRefFromStringRef(Text)),
                  /*LowerCase=*/true)
          .substr(0, 16);
  return C;
}

llvm::Expected<ExtractionConfig> ExtractionConfig::load(llvm::StringRef Path) {
  llvm::ErrorOr<std::unique_ptr<llvm::MemoryBuffer>> Buffer =
      llvm::MemoryBuffer::getFile(Path);
  if (!Buffer)
    return llvm::createStringError(Buffer.getError(), "cannot read '%s': %s",
                                   Path.str().c_str(),
                                   Buffer.getError().message().c_str());
  return parse((*Buffer)->getBuffer(), Path);
}

/// \returns the qualified name of \p RD, as entries name it: that of the
/// template a specialization (explicit or not), or a member of one, is
/// instantiated from.
static std::string className(const CXXRecordDecl *RD) {
  if (const CXXRecordDecl *Pattern = RD->getTemplateInstantiationPattern())
    RD = Pattern;
  if (const auto *Spec = dyn_cast<ClassTemplateSpecializationDecl>(RD))
    return Spec->getSpecializedTemplate()->getQualifiedNameAsString();
  return RD->getQualifiedNameAsString();
}

SmartPointerKnowledge::Kind
SmartPointerKnowledge::kindOf(const CXXRecordDecl *RD) const {
  if (!C || !RD)
    return {};
  RD = RD->getCanonicalDecl();
  if (auto It = Kinds.find(RD); It != Kinds.end())
    return It->second;
  std::string Name = className(RD);
  Kind K;
  K.NeverNull = llvm::is_contained(C->NeverNull, Name);
  K.Trapped = llvm::is_contained(C->Trapped, Name);
  K.Nullable = llvm::is_contained(C->Nullable, Name);
  K.ExtentView = llvm::is_contained(C->ExtentViews, Name);
  K.CallableWrapper = llvm::is_contained(C->CallableWrappers, Name);
  K.StaticStorage = llvm::is_contained(C->StaticStorageTypes, Name);
  K.GcManaged = llvm::is_contained(C->GcManagedTypes, Name);
  K.Owner = llvm::is_contained(C->OwnerTypes, Name);
  // A class derived from a collected one is collected (as far as the
  // translation unit defines the class).
  if (!K.GcManaged && !C->GcManagedTypes.empty())
    if (const CXXRecordDecl *Def = RD->getDefinition())
      K.GcManaged = llvm::any_of(Def->bases(), [&](const CXXBaseSpecifier &B) {
        return kindOf(B.getType()->getAsCXXRecordDecl()).GcManaged;
      });
  Kinds[RD] = K;
  return K;
}

bool SmartPointerKnowledge::isGcManaged(const Expr *E) const {
  if (!C || C->GcManagedTypes.empty())
    return false;
  QualType T = E->getType();
  if (T.isNull())
    return false;
  if (T->isPointerType())
    T = T->getPointeeType();
  else if (!E->isGLValue() && !T->isReferenceType())
    return false;
  return kindOf(T.getNonReferenceType()->getAsCXXRecordDecl()).GcManaged;
}

bool SmartPointerKnowledge::isFromStaticStorageType(const Expr *E) const {
  if (!C || C->StaticStorageTypes.empty())
    return false;
  auto IsListed = [&](QualType T) {
    if (T->isPointerType())
      T = T->getPointeeType();
    return kindOf(T.getNonReferenceType()->getAsCXXRecordDecl()).StaticStorage;
  };
  // Through copies (a copy holds what the original does) and temporaries.
  while (true) {
    E = E->IgnoreParens();
    if (const auto *FE = dyn_cast<FullExpr>(E))
      E = FE->getSubExpr();
    else if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E))
      E = MTE->getSubExpr();
    else if (const auto *BTE = dyn_cast<CXXBindTemporaryExpr>(E))
      E = BTE->getSubExpr();
    else if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E);
             ICE && llvm::is_contained({CK_NoOp, CK_LValueToRValue,
                                        CK_ConstructorConversion,
                                        CK_UserDefinedConversion},
                                       ICE->getCastKind()))
      E = ICE->getSubExpr();
    else if (const auto *Copy = dyn_cast<CXXConstructExpr>(E);
             Copy && Copy->getNumArgs() >= 1 &&
             Copy->getConstructor()->isCopyOrMoveConstructor())
      E = Copy->getArg(0);
    else
      break;
  }
  QualType T = E->getType();
  // An expression of a template that has no type (a ParenListExpr: the
  // initializer of a capture of a lambda in a generic lambda) is of none.
  if (T.isNull())
    return false;
  if (T->isRecordType() && IsListed(T))
    return true;
  if (T->isIntegralOrEnumerationType() || T->isRealFloatingType())
    return false;
  // A field of one (not a reference member, bound to anything).
  if (const auto *ME = dyn_cast<MemberExpr>(E))
    return isa<FieldDecl>(ME->getMemberDecl()) &&
           !ME->getMemberDecl()->getType()->isReferenceType() &&
           IsListed(ME->getBase()->getType());
  // What a member function called on one returns: a pointer or a view of
  // what it holds, not another object it makes (`createCFString()` returns
  // a RetainPtr to a fresh string).
  if (!T->isPointerType() && !lifetimes::isGslPointerType(T))
    return false;
  if (const auto *Member = dyn_cast<CXXMemberCallExpr>(E))
    return Member->getImplicitObjectArgument() &&
           IsListed(Member->getImplicitObjectArgument()->getType());
  if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(E);
      Op && Op->getNumArgs() &&
      isa_and_nonnull<CXXMethodDecl>(Op->getDirectCallee()) &&
      cast<CXXMethodDecl>(Op->getDirectCallee())->isInstance())
    return IsListed(Op->getArg(0)->getType());
  return false;
}

bool SmartPointerKnowledge::knowsExtent(QualType T) const {
  const CXXRecordDecl *RD = T.getNonReferenceType()->getAsCXXRecordDecl();
  return RD && (llvm::is_contained({"span", "basic_string_view"},
                                   getStdClassName(RD)) ||
                kindOf(RD).ExtentView);
}

bool SmartPointerKnowledge::isCallableWrapper(const CXXRecordDecl *RD) const {
  return RD && (lifetimes::isStdCallableWrapperType(RD) ||
                kindOf(RD).CallableWrapper);
}

bool SmartPointerKnowledge::isFollowed(QualType T) const {
  return isFollowed(T->getAsCXXRecordDecl());
}

bool SmartPointerKnowledge::isObserver(const CXXMethodDecl *MD) const {
  if (!MD || !MD->isInstance() || !kindOf(MD->getParent()).any())
    return false;
  if (const auto *Conversion = dyn_cast<CXXConversionDecl>(MD))
    return Conversion->getConversionType()->isBooleanType();
  if (MD->getNumParams() != 0)
    return false;
  if (MD->getIdentifier())
    return llvm::is_contained(C->PointerAccessors, MD->getName());
  return llvm::is_contained({OO_Star, OO_Arrow, OO_Exclaim},
                            MD->getOverloadedOperator());
}

const CXXRecordDecl *
SmartPointerKnowledge::observedClass(const Expr *Pointer,
                                     const CXXMethodDecl **Method) const {
  if (!C)
    return nullptr;
  Pointer = Pointer->IgnoreParenImpCasts();
  const CXXMethodDecl *MD = nullptr;
  if (const auto *Call = dyn_cast<CXXMemberCallExpr>(Pointer))
    MD = Call->getMethodDecl();
  else if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(Pointer);
           Op && Op->getNumArgs() == 1)
    MD = dyn_cast_or_null<CXXMethodDecl>(Op->getDirectCallee());
  // `*p` gives what `p` points to, not the pointer it holds.
  if (!isObserver(MD) || MD->getOverloadedOperator() == OO_Star ||
      !MD->getReturnType()->isPointerType())
    return nullptr;
  if (Method)
    *Method = MD;
  return MD->getParent();
}

SmartPointerKnowledge::PointerNullness
SmartPointerKnowledge::nullnessOf(const Expr *Pointer) const {
  const CXXMethodDecl *MD = nullptr;
  const CXXRecordDecl *RD = observedClass(Pointer, &MD);
  if (!RD)
    return {};
  Kind K = kindOf(RD);
  if (K.NeverNull)
    return {Nullness::NonNull, RD};
  if (K.Trapped && MD->getOverloadedOperator() == OO_Arrow)
    return {Nullness::Trapped, RD};
  return {};
}

const Expr *SmartPointerKnowledge::getGuarded(const Expr *E) const {
  if (!C || C->Guardians.empty())
    return nullptr;
  E = E->IgnoreImplicit();
  if (const auto *Construct = dyn_cast<CXXConstructExpr>(E);
      Construct && Construct->getNumArgs() == 1 &&
      Construct->getConstructor()->isCopyOrMoveConstructor())
    E = Construct->getArg(0)->IgnoreImplicit();
  const auto *Call = dyn_cast<CallExpr>(E);
  const FunctionDecl *Callee = Call ? Call->getDirectCallee() : nullptr;
  if (!Callee || Call->getNumArgs() != 1 ||
      !Call->getArg(0)->getType()->isPointerType() || !isGuardian(Callee))
    return nullptr;
  return Call->getArg(0);
}

SmartPointerKnowledge::Role
SmartPointerKnowledge::roleOf(const FunctionDecl *FD) const {
  if (!C || !FD ||
      (C->StaticStorageWrappers.empty() && C->Guardians.empty() &&
       C->Allocators.empty() && C->BoundaryPatterns.empty()))
    return {};
  auto [It, Inserted] = Roles.try_emplace(FD->getCanonicalDecl());
  if (Inserted) {
    // A member of a class template, or of an explicit specialization of
    // one, is named as in the template.
    const FunctionDecl *Named = FD;
    if (const FunctionDecl *Pattern =
            FD->getTemplateInstantiationPattern(/*ForDefinition=*/false))
      Named = Pattern;
    const auto *Class = dyn_cast<CXXRecordDecl>(Named->getDeclContext());
    std::string Name = Class
                           ? className(Class) + "::" + Named->getNameAsString()
                           : Named->getQualifiedNameAsString();
    It->second.StaticStorageWrapper =
        llvm::is_contained(C->StaticStorageWrappers, Name);
    It->second.Guardian = llvm::is_contained(C->Guardians, Name);
    It->second.Allocator = llvm::is_contained(C->Allocators, Name);
    for (auto [I, P] : llvm::enumerate(C->BoundaryPatterns))
      if (P.match(Name)) {
        It->second.Boundary = I;
        break;
      }
  }
  return It->second;
}

bool SmartPointerKnowledge::isFreshAllocation(
    const Expr *E, const FunctionDecl **Configured) const {
  E = E->IgnoreParens();
  // An object constructed in a fresh allocation (`new (malloc(n)) T`) is.
  if (const auto *New = dyn_cast<CXXNewExpr>(E))
    return llvm::all_of(New->placement_arguments(), [&](const Expr *Arg) {
      return !Arg->getType()->isPointerType() ||
             isFreshAllocation(Arg->IgnoreParenImpCasts(), Configured);
    });
  const auto *Call = dyn_cast<CallExpr>(E);
  const FunctionDecl *FD = Call ? Call->getDirectCallee() : nullptr;
  if (!FD)
    return false;
  // Not declared in a file, but by clang.
  if (llvm::is_contained(
          {Builtin::BI__builtin_operator_new, Builtin::BI__builtin_malloc,
           Builtin::BI__builtin_calloc, Builtin::BI__builtin_realloc},
          FD->getBuiltinID()) ||
      FD->isReplaceableGlobalAllocationFunction())
    return true;
  if (roleOf(FD).Allocator) {
    if (Configured)
      *Configured = FD;
    return true;
  }
  if (!System || !System->isSystem(FD))
    return false;
  switch (FD->getBuiltinID()) {
  case Builtin::BIalloca:
  case Builtin::BI__builtin_alloca:
    return false;
  case Builtin::BIstrdup:
    return true;
  default:
    break;
  }
  if (FD->hasAttr<RestrictAttr>() || FD->hasAttr<AllocSizeAttr>())
    return true;
  const auto *MD = dyn_cast<CXXMethodDecl>(FD);
  return MD && MD->getParent()->isInStdNamespace() && MD->getIdentifier() &&
         MD->getName() == "allocate";
}

std::optional<llvm::StringRef>
SmartPointerKnowledge::boundaryPattern(const FunctionDecl *FD) const {
  if (std::optional<unsigned> I = roleOf(FD).Boundary)
    return llvm::StringRef(C->BoundaryFunctions[*I]);
  return std::nullopt;
}
