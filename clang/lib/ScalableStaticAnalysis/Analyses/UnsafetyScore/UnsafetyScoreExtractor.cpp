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
#include "UnsafetyScoreSystem.h"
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
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/xxhash.h"
#include <algorithm>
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

/// \returns whether \p E, as the new value of a pointer or smart pointer, is
/// null: a null pointer constant, or an empty initialization (`{}`,
/// `std::unique_ptr<T>()`).
bool isNullValue(const Expr *E, ASTContext &Ctx) {
  E = E->IgnoreImplicit();
  // `u.reset()` passes `pointer()` by default.
  if (const auto *Default = dyn_cast<CXXDefaultArgExpr>(E))
    return isNullValue(Default->getExpr(), Ctx);
  if (isa<CXXScalarValueInitExpr, ImplicitValueInitExpr>(E) ||
      E->isNullPointerConstant(Ctx, Expr::NPC_ValueDependentIsNotNull))
    return true;
  if (const auto *Init = dyn_cast<InitListExpr>(E))
    return Init->getNumInits() == 0 ||
           (Init->getNumInits() == 1 && isNullValue(Init->getInit(0), Ctx));
  if (const auto *Construct = dyn_cast<CXXConstructExpr>(E))
    return Construct->getNumArgs() == 0 ||
           (Construct->getNumArgs() == 1 &&
            !Construct->getConstructor()->isCopyOrMoveConstructor() &&
            isNullValue(Construct->getArg(0), Ctx));
  return false;
}

/// \returns the fields of the object a member function of the owner class
/// \p Owner is called on that its body \p Body may make null or release
/// what they point to (see Mechanism::OwnerInvariant), wherever it does:
/// assigning null (`p = nullptr`, `u = {}`), deleting or freeing `p`,
/// `u.reset()` (or `u.reset(nullptr)`), `u.release()`, swapping, moving or
/// exchanging `u` (`std::move(u)`, `std::exchange(u, ...)`), or destroying
/// it explicitly. Code of the lambdas and blocks it defines counts too.
llvm::DenseSet<const FieldDecl *> findNulledFields(const Stmt *Body,
                                                   const CXXRecordDecl &Owner,
                                                   ASTContext &Ctx) {
  llvm::DenseSet<const FieldDecl *> Nulled;
  auto Note = [&](const Expr *Obj) {
    // `delete u.get()`.
    if (const auto *Get =
            dyn_cast<CXXMemberCallExpr>(Obj->IgnoreParenImpCasts());
        Get && Get->getMethodDecl() && Get->getMethodDecl()->getIdentifier() &&
        Get->getMethodDecl()->getName() == "get")
      Obj = Get->getImplicitObjectArgument();
    if (const FieldDecl *F = getFieldOfThis(Obj, Owner))
      Nulled.insert(F);
  };
  auto Named = [](const FunctionDecl *FD, llvm::StringRef Name) {
    return FD && FD->getIdentifier() && FD->getName() == Name;
  };
  llvm::SmallVector<const Stmt *, 32> Worklist{Body};
  while (!Worklist.empty()) {
    const Stmt *S = Worklist.pop_back_val();
    if (!S)
      continue;
    if (const auto *Block = dyn_cast<BlockExpr>(S))
      Worklist.push_back(Block->getBody());
    llvm::append_range(Worklist, S->children());
    if (const auto *BO = dyn_cast<BinaryOperator>(S)) {
      if (BO->getOpcode() == BO_Assign && isNullValue(BO->getRHS(), Ctx))
        Note(BO->getLHS());
      continue;
    }
    if (const auto *Delete = dyn_cast<CXXDeleteExpr>(S)) {
      Note(Delete->getArgument());
      continue;
    }
    // Casting to an rvalue reference, as `std::move` does, lets the
    // object be moved from.
    if (const auto *Cast = dyn_cast<ExplicitCastExpr>(S)) {
      if (Cast->getTypeAsWritten()->isRValueReferenceType())
        Note(Cast->getSubExpr());
      continue;
    }
    const auto *Call = dyn_cast<CallExpr>(S);
    if (!Call)
      continue;
    const FunctionDecl *Callee = Call->getDirectCallee();
    if (const auto *MCE = dyn_cast<CXXMemberCallExpr>(Call)) {
      const CXXMethodDecl *MD = MCE->getMethodDecl();
      bool Nulls = isa_and_nonnull<CXXDestructorDecl>(MD) ||
                   Named(MD, "release") || Named(MD, "swap") ||
                   (Named(MD, "reset") && (MCE->getNumArgs() == 0 ||
                                           isNullValue(MCE->getArg(0), Ctx)));
      if (Nulls)
        Note(MCE->getImplicitObjectArgument());
      if (Named(MD, "swap"))
        llvm::for_each(MCE->arguments(), Note);
      continue;
    }
    if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(Call)) {
      if (Op->getOperator() == OO_Equal && Op->getNumArgs() == 2 &&
          isNullValue(Op->getArg(1), Ctx))
        Note(Op->getArg(0));
      continue;
    }
    // `std::move(u)`, `std::forward<T>(u)`, `std::exchange(u, v)`, any
    // `swap(u, v)` (found by argument-dependent lookup, say), and `free(p)`.
    if (Callee && ((Callee->isInStdNamespace() &&
                    (Named(Callee, "move") || Named(Callee, "forward") ||
                     Named(Callee, "exchange"))) ||
                   Named(Callee, "swap") || Named(Callee, "free")))
      llvm::for_each(Call->arguments(), Note);
  }
  return Nulled;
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

/// \returns whether converting a value of type \p From to type \p To removes
/// a qualifier at any level of indirection, as `const_cast<T *>(cp)` does.
bool removesQualifiers(QualType From, QualType To, const ASTContext &Ctx) {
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
  return removesQualifiers(From, To, Ctx);
}

/// \returns whether a glvalue of type \p To may access an object of any type:
/// \p To is `void`, `char`, `unsigned char` or `std::byte` (in C, any
/// character type).
bool accessesAnyObject(QualType To, const ASTContext &Ctx) {
  To = Ctx.getCanonicalType(To).getUnqualifiedType();
  return To->isVoidType() || To->isStdByteType() ||
         (To->isCharType() && (!Ctx.getLangOpts().CPlusPlus ||
                               !To->isSpecificBuiltinType(BuiltinType::SChar)));
}

/// \returns whether accessing an object of type \p From through a glvalue of
/// type \p To is allowed by the aliasing rules: through `char`, `unsigned
/// char` and `std::byte` (in C, any character type), or as the signed or
/// unsigned variant of its type.
bool mayAlias(QualType To, QualType From, const ASTContext &Ctx) {
  if (accessesAnyObject(To, Ctx))
    return true;
  To = Ctx.getCanonicalType(To).getUnqualifiedType();
  From = Ctx.getCanonicalType(From).getUnqualifiedType();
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
/// representation if its bytes are those of another type: a pointer (to an
/// object, a function or a member, or a block), a `bool`, an object of a
/// dynamic class (its virtual table pointer), or an aggregate holding one;
/// with \p Enums, in C++, an enumeration without a fixed underlying type
/// too, whose values are limited to the bits its enumerators need (one with
/// a fixed type, and any C enumeration, has every value of that type).
bool mayHaveTrapRepresentation(QualType T, const ASTContext &Ctx, bool Enums,
                               unsigned Depth = 0) {
  T = T.getCanonicalType();
  if (T->isAnyPointerType() || T->isBlockPointerType() ||
      T->isMemberPointerType() || T->isBooleanType())
    return true;
  if (const auto *ET = T->getAs<EnumType>())
    return Enums && Ctx.getLangOpts().CPlusPlus && !ET->getDecl()->isFixed();
  if (const ArrayType *AT = Ctx.getAsArrayType(T))
    return mayHaveTrapRepresentation(AT->getElementType(), Ctx, Enums,
                                     Depth + 1);
  const RecordDecl *RD = T->getAsRecordDecl();
  if (!RD || !(RD = RD->getDefinition()))
    return false;
  if (Depth > 8)
    return true;
  const auto *CRD = dyn_cast<CXXRecordDecl>(RD);
  if (CRD && CRD->isDynamicClass())
    return true;
  auto MayHave = [&](QualType Sub) {
    return mayHaveTrapRepresentation(Sub, Ctx, Enums, Depth + 1);
  };
  if (llvm::any_of(RD->fields(),
                   [&](const FieldDecl *F) { return MayHave(F->getType()); }))
    return true;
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

/// \returns \p E without the conversions that only view the object it
/// points to as bytes: to `void *`, `char *`, `unsigned char *` or
/// `std::byte *` (accessesAnyObject), implicit or explicit, and those that
/// only add qualifiers.
const Expr *withoutByteViews(const Expr *E, const ASTContext &Ctx) {
  while (true) {
    E = E->IgnoreParens();
    const auto *CE = dyn_cast<CastExpr>(E);
    if (!CE ||
        !(CE->getCastKind() == CK_NoOp ||
          (CE->getCastKind() == CK_BitCast && CE->getType()->isPointerType() &&
           accessesAnyObject(CE->getType()->getPointeeType(), Ctx))))
      return E;
    E = CE->getSubExpr();
  }
}

/// \returns the type of the elements of the standard `shared_ptr` type \p T
/// (of an array, its elements), if \p T is one.
QualType getSharedPointerElementType(QualType T, const ASTContext &Ctx) {
  const auto *Spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(
      T.getNonReferenceType()->getAsCXXRecordDecl());
  if (!Spec || !Spec->isInStdNamespace() || !Spec->getIdentifier() ||
      Spec->getName() != "shared_ptr" || Spec->getTemplateArgs().size() < 1 ||
      Spec->getTemplateArgs()[0].getKind() != TemplateArgument::Type)
    return QualType();
  QualType Element = Spec->getTemplateArgs()[0].getAsType();
  if (const ArrayType *AT = Ctx.getAsArrayType(Element))
    Element = AT->getElementType();
  return Element;
}

/// Where a builtin copies bytes: the index of the argument pointing to where
/// it copies, and of the one pointing to what it copies.
struct ByteCopy {
  unsigned Dest;
  unsigned Source;
};

/// \returns where \p FD copies bytes, if it is `memcpy`, `memmove`,
/// `mempcpy`, `memccpy`, `bcopy` or a builtin they may be (which may be
/// declared implicitly, nowhere: not in a system header).
std::optional<ByteCopy> getByteCopy(const FunctionDecl &FD) {
  switch (FD.getBuiltinID()) {
  case Builtin::BImemcpy:
  case Builtin::BImemmove:
  case Builtin::BImempcpy:
  case Builtin::BImemccpy:
  case Builtin::BI__builtin_memcpy:
  case Builtin::BI__builtin_memcpy_inline:
  case Builtin::BI__builtin_memmove:
  case Builtin::BI__builtin_mempcpy:
  case Builtin::BI__builtin___memcpy_chk:
  case Builtin::BI__builtin___memmove_chk:
  case Builtin::BI__builtin___mempcpy_chk:
  case Builtin::BI__builtin___memccpy_chk:
    return ByteCopy{0, 1};
  case Builtin::BIbcopy:
  case Builtin::BI__builtin_bcopy:
    return ByteCopy{1, 0};
  default:
    break;
  }
  // The functions of POSIX are builtins only with the GNU extensions; the
  // C library declares them anyway.
  if (!FD.isExternC() || !FD.getIdentifier() ||
      !FD.getDeclContext()->getRedeclContext()->isTranslationUnit())
    return std::nullopt;
  if (llvm::is_contained({"mempcpy", "memccpy"}, FD.getName()))
    return ByteCopy{0, 1};
  if (FD.getName() == "bcopy")
    return ByteCopy{1, 0};
  return std::nullopt;
}

/// \returns whether \p FD sets bytes to a value, as `memset` does (`bzero`
/// only sets them to zero).
bool isByteSet(const FunctionDecl &FD) {
  switch (FD.getBuiltinID()) {
  case Builtin::BImemset:
  case Builtin::BI__builtin_memset:
  case Builtin::BI__builtin_memset_inline:
  case Builtin::BI__builtin___memset_chk:
    return true;
  default:
    return false;
  }
}

/// \returns the type of the objects the pointer \p Dest points to before it
/// is viewed as bytes (of an array, its elements), if bytes written there
/// may make a trap representation (mayHaveTrapRepresentation).
QualType getTrapDestination(const Expr *Dest, const ASTContext &Ctx) {
  QualType T = withoutByteViews(Dest, Ctx)->getType();
  if (!T->isPointerType())
    return QualType();
  QualType To = Ctx.getBaseElementType(T->getPointeeType());
  if (accessesAnyObject(To, Ctx) ||
      !mayHaveTrapRepresentation(To, Ctx, /*Enums=*/true))
    return QualType();
  return To;
}

/// \returns the source of copying the bytes \p Source points to (or holds,
/// for a range) into the objects \p Dest points to, if that is a bit cast:
/// those objects may have a trap representation, and the source points to
/// another type (bytes of no known type, a range, are another type).
const Expr *getByteCopyCastSource(const Expr *Dest, const Expr *Source,
                                  const ASTContext &Ctx) {
  QualType To = getTrapDestination(Dest, Ctx);
  if (To.isNull())
    return nullptr;
  Source = withoutByteViews(Source, Ctx);
  if (Source->getType()->isPointerType() &&
      Ctx.hasSameUnqualifiedType(
          To, Ctx.getBaseElementType(Source->getType()->getPointeeType())))
    return nullptr;
  return Source;
}

/// \returns whether \p DC is the namespace `std::ranges`, or one inline in
/// it.
bool isStdRanges(const DeclContext *DC) {
  while (const auto *NS = dyn_cast<NamespaceDecl>(DC)) {
    if (!NS->isInline())
      return NS->getIdentifier() && NS->getName() == "ranges" &&
             NS->getParent()->isStdNamespace();
    DC = NS->getParent();
  }
  return false;
}

/// \returns the source of the call \p Call of the system function \p FD, if
/// it is a standard algorithm copying elements into bytes (`std::copy`,
/// `std::copy_n`, `std::copy_backward`, `std::move`, `std::move_backward`,
/// their `std::ranges` objects, `std::char_traits<C>::copy` and `move`) and
/// so copies the bytes of another type into objects that may have a trap
/// representation, as `memcpy` would (getByteCopyCastSource). A copy into
/// elements of another type assigns them as the type system checks.
const Expr *getByteAlgorithmCastSource(const CallExpr &Call,
                                       const FunctionDecl &FD,
                                       const ASTContext &Ctx) {
  llvm::ArrayRef<const Expr *> Args(Call.getArgs(), Call.getNumArgs());
  StringRef Name;
  const Expr *Dest = nullptr;
  const Expr *Source = nullptr;
  if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(&Call)) {
    // `std::ranges::copy(...)` calls an object.
    if (Op->getOperator() != OO_Call || Args.empty())
      return nullptr;
    const auto *DRE = dyn_cast<DeclRefExpr>(Args[0]->IgnoreParenImpCasts());
    const auto *VD = DRE ? dyn_cast<VarDecl>(DRE->getDecl()) : nullptr;
    if (!VD || !VD->getIdentifier() || !isStdRanges(VD->getDeclContext()))
      return nullptr;
    Name = VD->getName();
    Args = Args.drop_front();
  } else if (const auto *MD = dyn_cast<CXXMethodDecl>(&FD)) {
    const CXXRecordDecl *RD = MD->getParent();
    if (!MD->isStatic() || !RD->isInStdNamespace() || !RD->getIdentifier() ||
        RD->getName() != "char_traits" || !MD->getIdentifier() ||
        (MD->getName() != "copy" && MD->getName() != "move") ||
        Args.size() != 3)
      return nullptr;
    Dest = Args[0];
    Source = Args[1];
  } else {
    if (!FD.isInStdNamespace() || !FD.getIdentifier())
      return nullptr;
    Name = FD.getName();
  }
  if (!Dest) {
    if (Args.size() < 2 ||
        !llvm::is_contained(
            {"copy", "copy_n", "copy_backward", "move", "move_backward"}, Name))
      return nullptr;
    Dest = Args.back();
    Source = Args.front();
  }
  QualType DestType = Dest->IgnoreParenImpCasts()->getType();
  if (!DestType->isPointerType() || DestType->isVoidPointerType() ||
      !accessesAnyObject(DestType->getPointeeType(), Ctx))
    return nullptr;
  return getByteCopyCastSource(Dest, Source, Ctx);
}

/// \returns the operand whose value the call \p Call of \p FD converts (a
/// pointer, or what a `shared_ptr` holds), if \p FD is a library function
/// that converts as a cast isUncheckedCastKind charges would, and does so
/// with the types of \p Call (see "Casts in the library" in UnsafetyScore.h).
/// \p System is whether \p FD is system code: the standard functions are
/// only recognized there (elsewhere, their bodies are scored).
const Expr *getLibraryCastOperand(const CallExpr &Call, const FunctionDecl &FD,
                                  bool System, const ASTContext &Ctx) {
  if (Call.isInstantiationDependent() || Call.getNumArgs() == 0)
    return nullptr;
  // Copying the bytes of an object into an object of another type with
  // values its bytes may not be, as `__builtin_bit_cast` would.
  if (std::optional<ByteCopy> Copy = getByteCopy(FD)) {
    if (std::max(Copy->Dest, Copy->Source) >= Call.getNumArgs())
      return nullptr;
    return getByteCopyCastSource(Call.getArg(Copy->Dest),
                                 Call.getArg(Copy->Source), Ctx);
  }
  // Setting the bytes of such an object to a value other than zero (zero
  // is a null pointer, `false`, and the first enumerator of an enumeration
  // without a fixed type, as on every target the score knows).
  if (isByteSet(FD)) {
    if (Call.getNumArgs() < 2 ||
        getTrapDestination(Call.getArg(0), Ctx).isNull())
      return nullptr;
    const Expr *Byte = Call.getArg(1);
    Expr::EvalResult Value;
    if (Byte->EvaluateAsInt(Value, Ctx) &&
        Value.Val.getInt().extOrTrunc(8).isZero())
      return nullptr;
    return Byte;
  }
  if (!System)
    return nullptr;
  if (const Expr *Source = getByteAlgorithmCastSource(Call, FD, Ctx))
    return Source;
  if (!FD.isInStdNamespace() || !FD.getIdentifier() || Call.getNumArgs() > 2)
    return nullptr;
  StringRef Name = FD.getName();
  const Expr *Operand = Call.getArg(0);
  // `std::bit_cast` is `__builtin_bit_cast`.
  if (Name == "bit_cast") {
    if (!mayHaveTrapRepresentation(Call.getType(), Ctx, /*Enums=*/true))
      return nullptr;
    return Operand;
  }
  // `std::start_lifetime_as<T>(p)` is `reinterpret_cast<T *>(p)`, of the
  // pointer before it is converted to `void *`.
  if (Name == "start_lifetime_as" || Name == "start_lifetime_as_array") {
    const Expr *Pointer = withoutByteViews(Operand, Ctx);
    if (!Call.getType()->isPointerType() ||
        !Pointer->getType()->isPointerType() ||
        mayAlias(Call.getType()->getPointeeType(),
                 Pointer->getType()->getPointeeType(), Ctx))
      return nullptr;
    return Pointer;
  }
  // The casts of `shared_ptr` are the casts of the pointers they hold.
  bool Static = Name == "static_pointer_cast";
  bool Reinterpret = Name == "reinterpret_pointer_cast";
  bool Const = Name == "const_pointer_cast";
  if (!Static && !Reinterpret && !Const)
    return nullptr;
  QualType To = getSharedPointerElementType(Call.getType(), Ctx);
  QualType From = getSharedPointerElementType(Operand->getType(), Ctx);
  if (To.isNull() || From.isNull())
    return nullptr;
  bool Unchecked;
  if (Const) {
    Unchecked = removesQualifiers(Ctx.getPointerType(From),
                                  Ctx.getPointerType(To), Ctx);
  } else if (Reinterpret) {
    Unchecked = !mayAlias(To, From, Ctx);
  } else {
    // A downcast, or a conversion from `void *`.
    const CXXRecordDecl *Derived = To->getAsCXXRecordDecl();
    const CXXRecordDecl *Base = From->getAsCXXRecordDecl();
    Unchecked = (Derived && Base && Derived->hasDefinition() &&
                 Derived->getCanonicalDecl() != Base->getCanonicalDecl() &&
                 Derived->isDerivedFrom(Base)) ||
                (From->isVoidType() && !mayAlias(To, From, Ctx));
  }
  if (!Unchecked)
    return nullptr;
  return Operand;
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

/// \returns whether a parameter of type \p T is an aggregate of class type
/// (no base, no constructor) passed by value, whose pointer fields the
/// function reads as the caller passed them (see ParameterOrigin::Exact):
/// what a call knows about the pointers it initializes them with (a braced
/// list) decides what the function exports about them.
bool passesFields(QualType T) {
  const auto *RD = T->getAsRecordDecl();
  if (!RD || RD->isUnion())
    return false;
  const auto *CRD = dyn_cast<CXXRecordDecl>(RD);
  return !CRD || (CRD->hasDefinition() && CRD->isAggregate() &&
                  CRD->getNumBases() == 0);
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
/// it: they are exported for the object (ParameterOrigin::Exact), and each
/// call decides them by what it knows about the view, as it would decide
/// them for a pointer.
bool isViewAccessor(const FunctionDecl *FD) {
  const auto *MD = dyn_cast<CXXMethodDecl>(FD);
  return MD && MD->isConst() && exportsForObject(MD) &&
         isViewType(MD->getFunctionObjectParameterType());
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

/// Finds what system code (see UnsafetyScoreSystem.h) may call outside it.
class SystemCodeScanner {
public:
  explicit SystemCodeScanner(const SystemRoots &Roots) : Roots(Roots) {}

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

  /// \returns whether \p D is system code, which is not scored but modeled
  /// where it is used. Every "system header" and "system function" of the
  /// extractor means this.
  bool isSystem(const Decl *D) const { return Roots.isSystem(D); }

  /// \returns whether \p FD, a function of system code, may be a function
  /// of the project nonetheless: the translation unit has no definition of
  /// it (SystemRoots::isDeclaredOnly), and it is not a builtin, implicit or
  /// internal, which only the library or this translation unit may define.
  bool mayBeDefinedElsewhere(const FunctionDecl &FD) const {
    return !FD.isImplicit() && !FD.getBuiltinID() && FD.isExternallyVisible() &&
           Roots.isDeclaredOnly(&FD);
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

  const SystemRoots &Roots;
  llvm::DenseMap<const FunctionDecl *, Edges> Scanned;
  llvm::DenseMap<const FunctionDecl *,
                 llvm::SmallVector<const FunctionDecl *, 4>>
      Reached;
};

/// The most levels of indirection counted for one value, and the deepest
/// nesting of pointers and references followed to count them.
constexpr unsigned MaxIndirectionLevels = 64;
constexpr unsigned MaxIndirectionDepth = 8;

/// \returns whether an object of class \p RD owns what it points to, which
/// lives as long as it does: an owner (`[[gsl::Owner]]`, as the standard
/// containers and strings are), or a standard smart pointer.
bool ownsWhatItPointsTo(const CXXRecordDecl *RD) {
  if (lifetimes::isGslOwnerType(RD))
    return true;
  return RD->isInStdNamespace() && RD->getIdentifier() &&
         llvm::is_contained({"unique_ptr", "shared_ptr", "weak_ptr"},
                            RD->getName());
}

/// Calls \p Fn on each type template argument of \p Spec, those of packs
/// among them.
void forEachTypeArgument(const ClassTemplateSpecializationDecl *Spec,
                         llvm::function_ref<void(QualType)> Fn) {
  for (const TemplateArgument &Arg : Spec->getTemplateArgs().asArray()) {
    if (Arg.getKind() == TemplateArgument::Type)
      Fn(Arg.getAsType());
    else if (Arg.getKind() == TemplateArgument::Pack)
      for (const TemplateArgument &P : Arg.pack_elements())
        if (P.getKind() == TemplateArgument::Type)
          Fn(P.getAsType());
  }
}

/// Counts how many levels of indirection a value of a type has, each of
/// which an indirect call or an escape charges (see UnsafetyScore.h):
/// pointers to objects, references, and views (gsl::Pointer types), and
/// those of the elements of arrays, of the fields and bases of the classes
/// it holds or points to (the captures of a closure among them), and of the
/// values an owner (a container, a string, a smart pointer) holds, which
/// are its type arguments: what the owner itself points to lives as long as
/// it does. What a view refers to, what a type-erased callable
/// (`std::function`, a block) or owner (`std::any`) holds, an incomplete class,
/// a class that holds itself again through pointers, and a class reached
/// through more than MaxIndirectionDepth pointers and references, each count as
/// one more (and a `void *` as one). Classes held by value nest as deep as they
/// do (they cannot hold themselves). A specialization of a class template that
/// the translation unit did not instantiate counts what it is given (the levels
/// of its type arguments) and what its template declares: the levels of the
/// fields and bases whose type does not depend on its arguments, and, for those
/// that do, their pointers and references, plus one for a type other than a
/// template parameter (a dependent class) -- so the count of a type depends
/// only on what the translation unit declares. At most MaxIndirectionLevels.
class IndirectionCounter {
public:
  explicit IndirectionCounter(const ASTContext &Ctx) : Ctx(Ctx) {}

  unsigned count(QualType T) {
    if (T.isNull() || T->isDependentType())
      return 0;
    llvm::SmallPtrSet<const RecordDecl *, 2> Cycles;
    return std::min(countType(T, 0, Cycles), MaxIndirectionLevels);
  }

private:
  /// \p Depth is the number of pointers and references followed; \p Cycles
  /// collects the classes being counted that were reached again.
  unsigned countType(QualType T, unsigned Depth,
                     llvm::SmallPtrSetImpl<const RecordDecl *> &Cycles) {
    unsigned Levels = 0;
    while (true) {
      if (const auto *Ref = T->getAs<ReferenceType>()) {
        T = Ref->getPointeeType();
      } else if (T->isObjectPointerType()) {
        T = T->getPointeeType();
      } else if (const ArrayType *AT = Ctx.getAsArrayType(T)) {
        T = AT->getElementType();
        continue;
      } else {
        break;
      }
      ++Levels;
      ++Depth;
    }
    // What a `void *` points to is not known: one level, as for a view.
    if (T->isBlockPointerType() || T->isVoidPointerType() ||
        lifetimes::isGslPointerType(T))
      return Levels + 1;
    const auto *RD = T->getAsRecordDecl();
    if (!RD)
      return Levels;
    if (Depth > MaxIndirectionDepth)
      return Levels + 1;
    return Levels + countRecord(RD, Depth, Cycles);
  }

  unsigned countRecord(const RecordDecl *RD, unsigned Depth,
                       llvm::SmallPtrSetImpl<const RecordDecl *> &Cycles) {
    RD = cast<RecordDecl>(RD->getCanonicalDecl());
    if (Visiting.contains(RD)) {
      Cycles.insert(RD);
      return 1;
    }
    if (auto It = Memo.find({RD, Depth}); It != Memo.end())
      return It->second;
    Visiting.insert(RD);
    llvm::SmallPtrSet<const RecordDecl *, 2> Inner;
    unsigned Levels = 0;
    auto Add = [&](QualType Sub) {
      if (Levels < MaxIndirectionLevels)
        Levels += countType(Sub, Depth, Inner);
    };
    const auto *CRD = dyn_cast<CXXRecordDecl>(RD);
    const auto *Spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(CRD);
    if (CRD && lifetimes::isStdCallableWrapperType(CRD)) {
      Levels = 1;
    } else if (CRD && ownsWhatItPointsTo(CRD)) {
      // An owner that is not a template (`std::any`) erases what it holds.
      if (Spec)
        forEachTypeArgument(Spec, Add);
      else
        Levels = 1;
    } else if (const RecordDecl *Def = RD->getDefinition()) {
      for (const FieldDecl *F : Def->fields())
        Add(F->getType());
      if (const auto *CDef = dyn_cast<CXXRecordDecl>(Def))
        for (const CXXBaseSpecifier &B : CDef->bases())
          Add(B.getType());
    } else if (const CXXRecordDecl *Pattern = getPattern(Spec)) {
      forEachTypeArgument(Spec, Add);
      for (const FieldDecl *F : Pattern->fields())
        Levels += countDeclared(F->getType(), Add);
      for (const CXXBaseSpecifier &B : Pattern->bases())
        Levels += countDeclared(B.getType(), Add);
    } else {
      Levels = 1;
    }
    Visiting.erase(RD);
    Inner.erase(RD);
    // What reaches a class still being counted depends on how it was
    // reached.
    if (Inner.empty())
      Memo[{RD, Depth}] = Levels;
    else
      Cycles.insert_range(Inner);
    return Levels;
  }

  /// \returns the definition of the template (or partial specialization)
  /// that \p Spec, which has no definition, would be instantiated from.
  static const CXXRecordDecl *
  getPattern(const ClassTemplateSpecializationDecl *Spec) {
    if (!Spec)
      return nullptr;
    llvm::PointerUnion<ClassTemplateDecl *,
                       ClassTemplatePartialSpecializationDecl *>
        From = Spec->getSpecializedTemplateOrPartial();
    const CXXRecordDecl *Pattern =
        isa<ClassTemplateDecl *>(From)
            ? cast<ClassTemplateDecl *>(From)->getTemplatedDecl()
            : cast<ClassTemplatePartialSpecializationDecl *>(From);
    return Pattern ? Pattern->getDefinition() : nullptr;
  }

  /// \returns the levels of a field or base of type \p T that a template
  /// declares, beyond those of its type arguments (counted apart), adding
  /// those of a type that does not depend on them with \p Add.
  unsigned countDeclared(QualType T, llvm::function_ref<void(QualType)> Add) {
    if (!T->isDependentType()) {
      Add(T);
      return 0;
    }
    unsigned Levels = 0;
    while (true) {
      if (const auto *Ref = T->getAs<ReferenceType>())
        T = Ref->getPointeeType();
      else if (const auto *Ptr = T->getAs<PointerType>())
        T = Ptr->getPointeeType();
      else if (const ArrayType *AT = Ctx.getAsArrayType(T)) {
        T = AT->getElementType();
        continue;
      } else
        break;
      ++Levels;
    }
    return T->getAs<TemplateTypeParmType>() ? Levels : Levels + 1;
  }

  const ASTContext &Ctx;
  llvm::SmallPtrSet<const RecordDecl *, 8> Visiting;
  llvm::DenseMap<std::pair<const RecordDecl *, unsigned>, unsigned> Memo;
};

/// Collects the obligations of one contributor.
class ObligationCollector : public ConstDynamicRecursiveASTVisitor {
  /// An argument of a call, as it is known while traversing.
  struct PendingArgument {
    const Expr *Arg;
    /// The parameter it initializes, and its type.
    unsigned Param;
    QualType ParamType;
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
    /// Whether the callee may store into the object (it is not a `const`
    /// method), which only matters then.
    bool StoresIntoObject = false;
    /// The obligations of what its callee may do with its arguments if the
    /// link unit does not define it, [UnresolvedBegin, UnresolvedEnd) in
    /// Out.Obligations until finishCalls moves them to the call.
    size_t UnresolvedBegin = 0;
    size_t UnresolvedEnd = 0;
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
  /// about an operation on it: of an argument of an indirect call, or of
  /// what escapes.
  struct ValueObligation {
    const Expr *Value;
    ValueLevel Level;
    /// Its index in Out.Obligations.
    size_t Index;
    /// For an Escape obligation, whether it stores into the object a member
    /// function is called on (ExportKind::Into).
    bool IntoThis = false;
    /// For an obligation about an argument of a call whose callee is not
    /// known, the call.
    const Expr *Call = nullptr;
    /// Whether it is charged only if the link unit does not define the
    /// callee of a call (CallSite::IfUnresolved).
    bool IfUnresolved = false;

    /// \returns whether, for an Escape obligation, the store is one the
    /// score is sure of, rather than one a callee that is not known may do.
    bool isDefinite() const { return !Call && !IfUnresolved; }
  };
  /// The Lifetime obligation of the outer level of a pointer argument of an
  /// indirect call, which what the call knows about it decides.
  struct IndirectArgument {
    const Expr *Call;
    const Expr *Arg;
    QualType ParamType;
    const Expr *FullExpression;
    bool EmittedElsewhere;
    size_t Index;
  };

public:
  ObligationCollector(
      ASTContext &Ctx, TrapOracle &Traps, LibraryChecks &Library,
      SafeBuffersModel &SafeBuffers, LifetimeSafetyModel &Lifetimes,
      SaferCppModel &SaferCpp, SystemCodeScanner &System,
      NullabilityModel &Nullability, IndirectionCounter &Indirection,
      llvm::function_ref<std::optional<EntityId>(const NamedDecl *)> AddEntity,
      bool StrictAliasing, UnsafetyScoreEntitySummary &Out)
      : Ctx(Ctx), SM(Ctx.getSourceManager()), Traps(Traps), Library(Library),
        SafeBuffers(SafeBuffers), Lifetimes(Lifetimes), SaferCpp(SaferCpp),
        System(System), Nullability(Nullability), Indirection(Indirection),
        AddEntity(AddEntity), StrictAliasing(StrictAliasing), Out(Out) {
    ShouldVisitTemplateInstantiations = true;
    ShouldVisitImplicitCode = false;
  }

  /// Completes the summary once every declaration of the contributor is
  /// collected.
  void finish() {
    Out.AddressTaken.assign(AddressTaken.begin(), AddressTaken.end());
    Out.Views.assign(Views.begin(), Views.end());
    Out.OpenNonNull.assign(OpenNonNull.begin(), OpenNonNull.end());
    // The declarations some obligation still trusts.
    llvm::DenseSet<EntityId> Trusted;
    auto Note = [&](const Obligation &O) {
      if ((O.By == Mechanism::UncheckedAnnotation ||
           O.By == Mechanism::LifetimeBound || O.By == Mechanism::Exported) &&
          O.Trusts)
        Trusted.insert(*O.Trusts);
    };
    llvm::for_each(Out.Obligations, Note);
    for (const CallSite &C : Out.Calls)
      llvm::for_each(C.IfUnresolved, Note);
    llvm::copy_if(
        TrustedDeclarations, std::back_inserter(Out.TrustedDeclarations),
        [&](const TrustedDeclaration &D) { return Trusted.contains(D.Decl); });
    if (!Out.NameFile && NameDecl)
      if (std::optional<FileLocation> L = locate(NameDecl->getLocation()))
        Out.NameFile = L->File;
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
    ValueObligations.clear();
    IndirectArguments.clear();
    ParamEscapes.clear();
    NotOwnConstructions.clear();
    ReturnedValues.clear();
    LocalAssignments.clear();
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
    NulledFields.clear();
    if (const auto *MD = dyn_cast_or_null<CXXMethodDecl>(FD);
        MD && MD->isInstance() &&
        !isa<CXXConstructorDecl, CXXDestructorDecl>(MD) &&
        !isa_and_nonnull<CoroutineBodyStmt>(MD->getBody()) &&
        isOwnerClass(MD->getParent()) && !System.isSystem(MD->getParent()))
      if ((OwnerId = AddEntity(MD->getParent()))) {
        Owner = MD->getParent();
        // Wherever the function makes a field null, it is not trusted for
        // it: what it does is seen without following its order.
        NulledFields = findNulledFields(MD->getBody(), *Owner, Ctx);
      }
    if (const auto *Ctor = dyn_cast_or_null<CXXConstructorDecl>(FD))
      for (const CXXCtorInitializer *Init : Ctor->inits())
        if (const auto *Construct =
                dyn_cast<CXXConstructExpr>(Init->getInit()->IgnoreImplicit()))
          ThisConstructions.insert(Construct);
    size_t FirstObligation = Out.Obligations.size();
    TraverseDecl(Contributor);
    // A coroutine's frame keeps its parameters, and the object it is called
    // on, until it is destroyed, which may be once the caller's objects are
    // gone.
    if (FD && FD->doesThisDeclarationHaveABody() &&
        isa<CoroutineBodyStmt>(FD->getBody()))
      addCoroutineEscapes(*FD);
    addReturnedClosureEscapes();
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
        if (!Target.isNull() && !isa<CXXDefaultInitExpr>(Init->getInit()))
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
    llvm::SmallVector<std::pair<const Expr *, const Expr *>> Borrows;
    for (const PendingCall &Call : PendingCalls) {
      if (Call.EmittedElsewhere)
        continue;
      for (const PendingArgument &Arg : Call.Args)
        if (isPointerLike(Arg.ParamType) || passesFields(Arg.ParamType) ||
            isViewType(Arg.ParamType))
          Borrows.push_back({Call.Call, Arg.Arg});
      if (isViewObject(Call))
        Borrows.push_back({Call.Call, Call.Object});
    }
    for (auto [Site, Pointer, Index] : NullObligations)
      Values.push_back(Pointer);
    // What is known without relying on declarations other translation units
    // see decides the calls' arguments; what relies on them is conditional
    // on all of them (those the analysis may have used).
    std::vector<EntityId> Assumed;
    auto RelyOn = [&](const Expr *E) { return declaredNonNull(E, Assumed); };
    NonNullResults Relying =
        analyzeNonNull(FD, Sites, Values, Ctx, RelyOn, StrictAliasing);
    Assumed = sortUnique(std::move(Assumed));
    NonNullResults NonNull =
        Assumed.empty() ? Relying
                        : analyzeNonNull(
                              FD, Sites, Values, Ctx,
                              [this](const Expr *E) {
                                return Nullability.isDeclaredNonNull(E);
                              },
                              StrictAliasing);
    for (auto [Site, Pointer, Index] : NullObligations) {
      Obligation &O = Out.Obligations[Index];
      if (NonNull.Dereferences.contains(Site) ||
          NonNull.Values.contains(Pointer)) {
        // A check wins over the owner invariant, and over the hardening of a
        // smart pointer.
        O.By = Mechanism::KnownNonNull;
        O.Assumes.clear();
        O.Trusts.reset();
      } else if (O.By == Mechanism::None && !Assumed.empty() &&
                 (Relying.Dereferences.contains(Site) ||
                  Relying.Values.contains(Pointer))) {
        O.By = Mechanism::KnownNonNull;
        O.Assumes = Assumed;
      }
    }
    ParameterOrigins Origins(FD);
    if (!FD) {
      finishCalls(nullptr, nullptr, Origins);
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
    for (auto [Site, Pointer, Index] : LifetimeObligations) {
      if (!Proven.Dereferences.contains(Site))
        continue;
      Obligation &O = Out.Obligations[Index];
      // A proof relying on the `lifetimebound` annotations of a callee names
      // it: the whole-program step decides whether they are trusted.
      if (const FunctionDecl *Callee = Proven.Trusting.lookup(Site)) {
        if (std::optional<EntityId> Trusted = trustUncheckedCallee(*Callee)) {
          O.By = Mechanism::LifetimeBound;
          O.Trusts = Trusted;
        }
        continue;
      }
      O.By = Mechanism::LifetimeSafety;
    }
    // What an indirect call knows about a pointer argument decides the
    // Lifetime obligation of its outer level, as it decides the exports of a
    // known callee.
    for (const IndirectArgument &A : IndirectArguments) {
      Obligation &O = Out.Obligations[A.Index];
      if (Proven.Arguments.contains(A.Arg)) {
        O.By = Mechanism::LifetimeSafety;
      } else if (!A.EmittedElsewhere) {
        CallArgument Known{0};
        SaferCpp.decideArgument(*FD, A.Call, A.Arg, A.ParamType,
                                A.FullExpression, Known);
        O.Conditional = std::move(Known.Conditional);
      }
    }

    // What WebKit's checkers would decide matters only for what nothing
    // else decides.
    for (auto [Site, Pointer, Index] : LifetimeObligations)
      if (Out.Obligations[Index].By == Mechanism::None)
        SaferCpp.decide(
            *FD,
            {Site, Pointer, FullExpressionOf.lookup(Site), CallOn.lookup(Site)},
            Out.Obligations[Index]);

    // What proves an obligation is preferred to trusting an annotation.
    for (size_t I = FirstObligation; I < Out.Obligations.size(); ++I)
      if (!trustsAnnotation(Out.Obligations[I].By))
        Out.Obligations[I].Trusts.reset();

    exportObligations(*FD, Origins, FirstObligation);
    finishCalls(FD, &Proven, Origins);
    addAnnotations(*FD);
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
      noteLocalAssignment(LHS, RHS);
      StoreTarget Target = classifyStorage(LHS);
      if (Target != StoreTarget::Own && !storesOffsetOf(LHS, RHS))
        addEscapes(RHS, QualType(), BO->getOperatorLoc(),
                   Target == StoreTarget::This);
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
    // What the model of the library charges at the call of a system function
    // the link unit may define is only charged if it does not (addCall).
    const FunctionDecl *Direct = Call->getDirectCallee();
    bool Library = Direct && !Call->getBuiltinCallee() &&
                   System.isSystem(Direct) &&
                   System.mayBeDefinedElsewhere(*Direct);
    size_t LibraryBegin = Out.Obligations.size();
    bool SavedInUnresolved = InUnresolved;
    InUnresolved |= Library;
    addCallEscapes(Call);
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
    addLibraryCast(Call, Loc);
    bool AddedBounds = addLibraryPrecondition(Call, Loc);
    // The views of the library are not scored: accessing an element through
    // one is charged here (a view of the scored code exports what its
    // accessors dereference, see isViewAccessor).
    if (Direct && System.isSystem(Direct))
      if (const Expr *View = getAccessedView(Call))
        addViewAccess(Call, View, Loc);
    InUnresolved = SavedInUnresolved;
    std::pair<size_t, size_t> LibraryCharges{
        LibraryBegin, Library ? Out.Obligations.size() : LibraryBegin};
    std::optional<unsigned> Contract;
    if (!AddedBounds && addSafeBuffersObligation(Call, Loc))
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
    addCall(Call, Loc, Contract, LibraryCharges);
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
        Ctor->getParent()->isInStdNamespace() &&
        Ctor->getParent()->getIdentifier() &&
        llvm::is_contained({"thread", "jthread"},
                           Ctor->getParent()->getName()) &&
        !Construct->isInstantiationDependent() &&
        !Ctor->isCopyOrMoveConstructor())
      for (const Expr *Arg : Construct->arguments())
        addEscapes(Arg, QualType(), Arg->getExprLoc());
    addDefaultConstruction(Construct);
    // As for a call (VisitCallExpr).
    const CXXConstructorDecl *Ctor = getConstructorCalled(Construct);
    bool Library =
        Ctor && System.isSystem(Ctor) && System.mayBeDefinedElsewhere(*Ctor);
    size_t LibraryBegin = Out.Obligations.size();
    bool SavedInUnresolved = InUnresolved;
    InUnresolved |= Library;
    bool AddedBounds =
        addLibraryPrecondition(Construct, Construct->getExprLoc());
    InUnresolved = SavedInUnresolved;
    std::pair<size_t, size_t> LibraryCharges{
        LibraryBegin, Library ? Out.Obligations.size() : LibraryBegin};
    std::optional<unsigned> Contract;
    if (!AddedBounds &&
        addSafeBuffersObligation(Construct, Construct->getExprLoc()))
      Contract = contractOf(Construct->getConstructor());
    addConstruction(Construct, Contract, LibraryCharges);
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
    addNewEscapes(E);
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
    // A variable of static or thread storage duration outlives the function.
    // What a constant initializer stores (its constructors among it) only
    // points to static storage.
    if (VD->hasGlobalStorage() && !isa<ParmVarDecl>(VD) && VD->getInit() &&
        VD->isThisDeclarationADefinition() != VarDecl::DeclarationOnly) {
      bool Constant = !VD->getType()->isDependentType() &&
                      !VD->getInit()->isValueDependent() &&
                      VD->hasConstantInitialization();
      if (!Constant)
        noteNotOwnConstructions(VD->getInit());
      addEscapes(VD->getInit(), VD->getType(), VD->getLocation(),
                 /*IntoThis=*/false, Constant);
    }
    noteRecordViews(VD->getType());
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
    ReturnedValues.push_back(Value);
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
    const auto *Explicit = dyn_cast<ExplicitCastExpr>(CE);
    addCast(Explicit ? Explicit->getSubExprAsWritten() : CE->getSubExpr(),
            CE->isGLValue(), CE->getExprLoc());
  }

  /// Adds a Cast obligation at \p Loc of converting \p Operand: the object it
  /// designates if \p Object, else its value.
  void addCast(const Expr *Operand, bool Object, SourceLocation Loc) {
    if (add(ObligationCategory::Cast, Loc))
      CastObligations.push_back({Operand, Object, Out.Obligations.size() - 1});
  }

  /// Adds the Cast obligation of the call \p Call at \p Loc of a library
  /// function that converts as an unchecked cast would
  /// (getLibraryCastOperand).
  void addLibraryCast(const CallExpr *Call, SourceLocation Loc) {
    const FunctionDecl *FD = Call->getDirectCallee();
    if (!FD)
      return;
    if (const Expr *Operand =
            getLibraryCastOperand(*Call, *FD, System.isSystem(FD), Ctx))
      addCast(Operand, /*Object=*/false, Loc);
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

  /// Adds the Escape obligations of the coroutine \p FD keeping its
  /// parameters in its frame: one per level of indirection of each, at the
  /// parameter, exported to the calls as an escape of what they pass would
  /// be; and one for `this`, if it has one, charged in its body as storing
  /// `this` is.
  void addCoroutineEscapes(const FunctionDecl &FD) {
    for (const ParmVarDecl *P : FD.parameters()) {
      QualType T = P->getType();
      unsigned Levels = Indirection.count(T);
      for (unsigned L = 0; L < Levels; ++L) {
        ValueLevel Level = ValueLevel::Inner;
        if (L == 0 && T->isReferenceType())
          Level = ValueLevel::Object;
        else if (L == 0 && T->isObjectPointerType())
          Level = ValueLevel::Pointer;
        if (add(ObligationCategory::Escape, P->getLocation()))
          ParamEscapes.push_back(
              {Out.Obligations.size() - 1, P->getFunctionScopeIndex(), Level});
      }
    }
    if (const auto *MD = dyn_cast<CXXMethodDecl>(&FD);
        MD && MD->isImplicitObjectMemberFunction())
      add(ObligationCategory::Escape, FD.getLocation());
  }

  /// Adds an Escape obligation for each variable of automatic storage
  /// duration (not a reference; or the object an init-capture by reference
  /// is bound to, if it is one) captured by reference by a closure whose
  /// value the function may return (ReturnedValues): it ends when the
  /// function returns, so the closure dangles whoever calls it, as a struct
  /// returned holding the address of a local does (whose use is charged as a
  /// dereference of what the call returns; the use of a capture in the
  /// closure's body is not one). The closures a returned value may hold are
  /// the lambdas in it, through what may hold one (`std::function`, a
  /// struct, a smart pointer to one: the subexpressions whose type has
  /// levels of indirection, not what a call computes from a lambda, as an
  /// algorithm's result), and those of the local variables it names,
  /// through their initializers and what is assigned to them. Returning is
  /// not an escape otherwise (see UnsafetyScore.h).
  void addReturnedClosureEscapes() {
    llvm::SmallPtrSet<const Decl *, 4> Visited;
    llvm::SmallPtrSet<const LambdaExpr *, 4> Charged;
    for (const Expr *Value : ReturnedValues)
      addReturnedClosureEscapes(Value, Visited, Charged, 0);
  }

  void addReturnedClosureEscapes(
      const Expr *E, llvm::SmallPtrSetImpl<const Decl *> &Visited,
      llvm::SmallPtrSetImpl<const LambdaExpr *> &Charged, unsigned Depth) {
    if (!E || Depth > 32 || E->isInstantiationDependent())
      return;
    E = E->IgnoreParens();
    if (const auto *L = dyn_cast<LambdaExpr>(E)) {
      if (CalledAtOnce.contains(L) || !Charged.insert(L).second)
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
        if (Dangles)
          add(ObligationCategory::Escape,
              C.isImplicit() ? L->getCaptureDefaultLoc() : C.getLocation());
      }
      for (const Expr *Init : L->capture_inits())
        addReturnedClosureEscapes(Init, Visited, Charged, Depth + 1);
      return;
    }
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E)) {
      const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
      if (!VD || !VD->hasLocalStorage() || isa<ParmVarDecl>(VD) ||
          !Visited.insert(VD).second)
        return;
      addReturnedClosureEscapes(VD->getInit(), Visited, Charged, Depth + 1);
      for (const Expr *Assigned : LocalAssignments.lookup(VD))
        addReturnedClosureEscapes(Assigned, Visited, Charged, Depth + 1);
      return;
    }
    // Only what may hold a closure carries one.
    if (!E->getType()->isDependentType() && !E->getType()->isVoidType() &&
        !Indirection.count(E->getType()))
      return;
    for (const Stmt *Child : E->children())
      if (const auto *Sub = dyn_cast_or_null<Expr>(Child))
        addReturnedClosureEscapes(Sub, Visited, Charged, Depth + 1);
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
                     isOwnedSmartPointer(Object);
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

  /// Adds an obligation of category \p C at \p Loc about one level \p Level
  /// of indirection of \p Value (see ValueObligation), decided by \p By; for
  /// an Escape obligation, of storing it into the object a member function
  /// is called on if \p IntoThis (ExportKind::Into). \returns whether it was
  /// added.
  bool addValueObligation(ObligationCategory C, SourceLocation Loc,
                          const Expr *Value, ValueLevel Level,
                          Mechanism By = Mechanism::None, bool IntoThis = false,
                          const Expr *Call = nullptr) {
    if (!add(C, Loc, By))
      return false;
    ValueObligations.push_back({Value, Level, Out.Obligations.size() - 1,
                                IntoThis, Call, InUnresolved});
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

  /// Notes that \p Value is assigned to \p Target, if it names a local
  /// variable (see addReturnedClosureEscapes).
  void noteLocalAssignment(const Expr *Target, const Expr *Value) {
    if (const auto *DRE = dyn_cast<DeclRefExpr>(Target->IgnoreParenImpCasts()))
      if (const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
          VD && VD->hasLocalStorage())
        LocalAssignments[VD].push_back(Value);
  }

  bool isNullPointer(const Expr *E) const {
    return E->isNullPointerConstant(Ctx, Expr::NPC_ValueDependentIsNotNull);
  }

  /// \returns the levels of indirection of the value of \p E: those of its
  /// type (IndirectionCounter), or, for a block literal, whose type does not
  /// show them, those of what it captures, as for the fields of a closure:
  /// one per variable it shares (`__block`), the levels of each variable it
  /// copies, and one for `this`.
  unsigned levelsOf(const Expr *E) {
    const auto *Block = dyn_cast<BlockExpr>(E->IgnoreParenImpCasts());
    if (!Block)
      return Indirection.count(E->getType());
    const BlockDecl *BD = Block->getBlockDecl();
    unsigned Levels = BD->capturesCXXThis();
    for (const BlockDecl::Capture &C : BD->captures())
      Levels += C.isByRef() ? 1 : Indirection.count(C.getVariable()->getType());
    return std::min(Levels, MaxIndirectionLevels);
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

  /// An argument whose levels of indirection a callee that is not known may
  /// dereference, index or store: the parameter it initializes, and whether
  /// it is the object of a member function (whose outer level, `this`, the
  /// callee neither dereferences nor indexes: as in the body of a known
  /// method, the call is charged the dereference, `p->f()`, and its bounds
  /// are those of its type).
  struct ChargedArgument {
    const Expr *Arg;
    QualType ParamType;
    bool IsObject = false;
    /// Whether only the outer level is charged: the object a constructor
    /// constructs, whose fields hold nothing yet.
    bool OnlyOuter = false;
    /// If the parameter is declared `noescape` by code the link unit does
    /// not have, the declaration trusted (see Annotations outside the link
    /// unit in UnsafetyScore.h): the escape of the outer level is decided
    /// by it.
    std::optional<EntityId> NoEscape = std::nullopt;
  };

  /// \returns how many levels of indirection the callee may reach through
  /// \p A: those of the value (levelsOf, through a conversion to `void *`),
  /// at least those of the type of the parameter; none for a null pointer
  /// constant.
  unsigned argumentLevels(const ChargedArgument &A) {
    if (A.Arg->isInstantiationDependent() || isNullPointer(A.Arg))
      return 0;
    if (A.OnlyOuter)
      return 1;
    return std::max(Indirection.count(A.ParamType),
                    levelsOf(withoutErasure(A.Arg)));
  }

  /// Adds the obligations of what a callee that is not known may do with
  /// each of the arguments \p Args of \p Call, at the argument: for each of
  /// its levels of indirection (argumentLevels), dereference it (Lifetime),
  /// index it (Bounds) and store it (Escape). The object a reference
  /// designates is neither dereferenced nor indexed (as the body of a known
  /// callee is charged neither for its reference parameters): it may only
  /// escape. What the call knows about a pointer argument decides the
  /// Lifetime obligation of its outer level (see collect), as whether it only
  /// points to static storage decides it and its Escape obligation. A
  /// parameter declared `noescape` (ChargedArgument::NoEscape) decides the
  /// Escape obligation of the outer level otherwise.
  void addArgumentObligations(const Expr *Call,
                              llvm::ArrayRef<ChargedArgument> Args) {
    for (const ChargedArgument &A : Args) {
      unsigned Levels = argumentLevels(A);
      const Expr *Arg = A.Arg;
      // The outer level is the pointer, or the object a reference designates.
      std::optional<ValueLevel> Outer;
      if (A.ParamType->isReferenceType())
        Outer = ValueLevel::Object;
      else if (withoutErasure(Arg)->getType()->isObjectPointerType())
        Outer = ValueLevel::Pointer;
      SourceLocation Loc = Arg->getExprLoc();
      for (unsigned L = 0; L < Levels; ++L) {
        ValueLevel Level = L == 0 && Outer ? *Outer : ValueLevel::Inner;
        if (Level != ValueLevel::Object && !(L == 0 && A.IsObject)) {
          bool Static =
              Level == ValueLevel::Pointer && outlivesAnyStorage(Arg, Level);
          if (addValueObligation(ObligationCategory::Lifetime, Loc, Arg, Level,
                                 Static ? Mechanism::StaticStorage
                                        : Mechanism::None,
                                 /*IntoThis=*/false, Call) &&
              Level == ValueLevel::Pointer && !Static)
            IndirectArguments.push_back({Call, Arg, A.ParamType, FullExpression,
                                         EmittedElsewhere > 0,
                                         Out.Obligations.size() - 1});
          addValueObligation(ObligationCategory::Bounds, Loc, Arg, Level,
                             Mechanism::None, /*IntoThis=*/false, Call);
        }
        Mechanism EscapeBy =
            outlivesAnyStorage(Arg, Level) ? Mechanism::StaticStorage
            : L == 0 && A.NoEscape         ? Mechanism::UncheckedAnnotation
                                           : Mechanism::None;
        if (addValueObligation(ObligationCategory::Escape, Loc, Arg, Level,
                               EscapeBy, /*IntoThis=*/false, Call) &&
            EscapeBy == Mechanism::UncheckedAnnotation)
          Out.Obligations.back().Trusts = A.NoEscape;
      }
    }
  }

  /// \returns the arguments of the indirect call \p Call, whose callee may
  /// be any function, matched with the parameters of its type \p Args, and
  /// the object of a call through a member pointer (`o` in `(o.*f)(x)`). If
  /// \p Proto, the type of the callee, declares a parameter `noescape`, its
  /// annotation is trusted, as that of the declaration holding the pointer
  /// (getCalleeHolder), if the call names one.
  llvm::SmallVector<ChargedArgument, 4>
  getIndirectArguments(const CallExpr *Call,
                       llvm::ArrayRef<PendingArgument> Args,
                       const FunctionProtoType *Proto) {
    llvm::SmallVector<ChargedArgument, 4> Charged;
    if (const auto *BO =
            dyn_cast<BinaryOperator>(Call->getCallee()->IgnoreParenImpCasts());
        BO && BO->isPtrMemOp()) {
      const Expr *Object = BO->getLHS();
      Charged.push_back({Object,
                         BO->getOpcode() == BO_PtrMemI
                             ? Object->getType()
                             : Ctx.getLValueReferenceType(Object->getType()),
                         /*IsObject=*/true});
    }
    for (const PendingArgument &Arg : Args) {
      ChargedArgument &A = Charged.emplace_back();
      A.Arg = Arg.Arg;
      A.ParamType = Arg.ParamType;
      if (Proto && Arg.Param < Proto->getNumParams() &&
          Proto->getExtParameterInfo(Arg.Param).isNoEscape())
        if (const DeclaratorDecl *Holder = getCalleeHolder(Call))
          A.NoEscape = trustUnchecked(Holder, /*Holder=*/true);
    }
    return Charged;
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
          {*Id, getReadableName(D), hasInternalLinkage(D),
           DeclarationLocation{L->File, L->Line, L->Column, L->Expansion},
           Holder});
    return Id;
  }

  /// \returns the entity of the callee \p FD the link unit may not define,
  /// whose annotations are trusted unchecked (trustUnchecked); none if a
  /// declaration of it names another symbol (`__asm__("name")`, an alias, a
  /// weak reference, an ifunc), as the code it reaches may be a definition of
  /// the link unit under another name, which the whole-program step does not
  /// match with it.
  std::optional<EntityId> trustUncheckedCallee(const FunctionDecl &FD) {
    for (const FunctionDecl *D : FD.redecls())
      if (D->hasAttr<AsmLabelAttr>() || D->hasAttr<AliasAttr>() ||
          D->hasAttr<WeakRefAttr>() || D->hasAttr<IFuncAttr>())
        return std::nullopt;
    return trustUnchecked(&FD, /*Holder=*/false);
  }

  /// \returns the arguments of the call or construction \p Call of
  /// \p Callee, matched with its parameters (variadic arguments with their
  /// own type), and the object of a member function, or the one a
  /// constructor constructs (whose outer level only, as its fields hold
  /// nothing yet). A parameter \p Callee declares `noescape` is trusted
  /// unchecked (trustUncheckedCallee): the call is only charged if the link
  /// unit does not define the callee.
  llvm::SmallVector<ChargedArgument, 4>
  getUnresolvedArguments(const Expr *Call, const FunctionDecl &Callee) {
    llvm::SmallVector<ChargedArgument, 4> Charged;
    if (isa<CXXConstructExpr>(Call))
      Charged.push_back({Call, Ctx.getLValueReferenceType(Call->getType()),
                         /*IsObject=*/true, /*OnlyOuter=*/true});
    lifetimes::FunctionCallInfo Info(Call);
    bool HasObject =
        isa<CallExpr>(Call) && lifetimes::hasImplicitObjectArg(Callee);
    for (auto [I, Arg] : llvm::enumerate(Info.Args)) {
      if (I == 0 && HasObject) {
        Charged.push_back({Arg,
                           Arg->getType()->isPointerType()
                               ? Arg->getType()
                               : Ctx.getLValueReferenceType(Arg->getType()),
                           /*IsObject=*/true});
        continue;
      }
      const ParmVarDecl *Param = lifetimes::getParamForArg(Callee, I);
      ChargedArgument &A = Charged.emplace_back();
      A.Arg = Arg;
      A.ParamType = Param ? Param->getType() : Arg->getType();
      if (Param && Param->hasAttr<NoEscapeAttr>())
        A.NoEscape = trustUncheckedCallee(Callee);
    }
    return Charged;
  }

  /// \returns whether the call of \p Callee, of kind \p Kind, may reach no
  /// function the link unit defines, so that what the callee may do with
  /// its arguments is recorded (CallSite::IfUnresolved), for the
  /// whole-program step to charge as for an indirect call if it finds no
  /// definition: the callee (for a virtual call, the method it names, whose
  /// override family the whole-program step looks up) is not defined in the
  /// translation unit, which is part of the link unit. System functions and
  /// functions without code of their own (implicit ones) are modeled where
  /// they are called instead.
  static bool mayBeUnresolved(const FunctionDecl &Callee) {
    return !Callee.isDefined();
  }

  /// Adds the Escape obligations, at \p Loc, of storing \p Init where it
  /// outlives the function (into the object a member function is called on
  /// if \p IntoThis, ExportKind::Into): one per level of indirection
  /// (levelsOf) of each value it stores (escapedValues), or, if \p Target,
  /// the type of what is initialized, is a reference, of the reference bound
  /// to \p Init. If \p Constant (a constant initializer), what it stores only
  /// points to static storage.
  void addEscapes(const Expr *Init, QualType Target, SourceLocation Loc,
                  bool IntoThis = false, bool Constant = false) {
    if (Init->isInstantiationDependent() ||
        (!Target.isNull() && Target->isDependentType()))
      return;
    auto Add = [&](const Expr *Value, unsigned Levels,
                   std::optional<ValueLevel> Outer) {
      for (unsigned L = 0; L < Levels; ++L) {
        ValueLevel Level = L == 0 && Outer ? *Outer : ValueLevel::Inner;
        addValueObligation(ObligationCategory::Escape, Loc, Value, Level,
                           Constant || outlivesAnyStorage(Value, Level)
                               ? Mechanism::StaticStorage
                               : Mechanism::None,
                           IntoThis);
      }
    };
    if (!Target.isNull() && Target->isReferenceType()) {
      Add(Init, Indirection.count(Target), ValueLevel::Object);
      return;
    }
    for (const Expr *Value : escapedValues(Init))
      Add(Value, storedLevels(Value),
          Value->getType()->isObjectPointerType()
              ? std::optional(ValueLevel::Pointer)
              : std::nullopt);
  }

  /// \returns the levels of indirection storing \p Value lets escape: those
  /// of its value (levelsOf), but only the pointer for what a `new`
  /// allocates (not in storage of the contributor's own), whose contents
  /// escape where it is initialized (addNewEscapes).
  unsigned storedLevels(const Expr *Value) {
    if (const auto *New = dyn_cast<CXXNewExpr>(Value->IgnoreParenImpCasts());
        New && !(New->getNumPlacementArgs() &&
                 classifyPointee(New->getPlacementArg(0)) == StoreTarget::Own))
      return 1;
    return levelsOf(Value);
  }

  /// \returns what initializing (or assigning) an object with \p E stores
  /// in it: the value of \p E (withoutErasure), nothing for a null pointer
  /// constant or a value-initialization (zero), the elements of a braced
  /// list (or of a parenthesized aggregate initialization), what a default
  /// member initializer or argument stores, or, for a construction, what it
  /// copies (by a copy or move constructor that is not user-provided, or of
  /// a system header), or the object it constructs (by another constructor
  /// of a system header given arguments; for a type-erased callable, what
  /// it wraps, whose levels its type does not show). Nothing for a
  /// construction given nothing, nor for one by a user-provided
  /// constructor, whose code stores what it is given in the object it
  /// constructs, a field of its `this`: those are its Into exports, charged
  /// at the construction unless the object is storage of the caller's own.
  llvm::SmallVector<const Expr *, 1> escapedValues(const Expr *E) const {
    while (true) {
      E = E->IgnoreParens();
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
    auto Elements = [&](llvm::ArrayRef<const Expr *> Inits,
                        const Expr *Filler) {
      llvm::SmallVector<const Expr *, 1> Values;
      for (const Expr *Init : Inits)
        if (Init)
          llvm::append_range(Values, escapedValues(Init));
      if (Filler)
        llvm::append_range(Values, escapedValues(Filler));
      return Values;
    };
    if (const auto *ILE = dyn_cast<InitListExpr>(E)) {
      if (const InitListExpr *Semantic = ILE->getSemanticForm())
        ILE = Semantic;
      return Elements(ILE->inits(),
                      ILE->hasArrayFiller() ? ILE->getArrayFiller() : nullptr);
    }
    if (const auto *PLE = dyn_cast<CXXParenListInitExpr>(E))
      return Elements(PLE->getInitExprs(), PLE->getArrayFiller());
    if (const auto *Loop = dyn_cast<ArrayInitLoopExpr>(E))
      return escapedValues(Loop->getCommonExpr()->getSourceExpr());
    const auto *Construct = dyn_cast<CXXConstructExpr>(E);
    if (!Construct)
      return {withoutErasure(E)};
    const CXXConstructorDecl *Ctor = Construct->getConstructor();
    while (Ctor && Ctor->isInheritingConstructor())
      Ctor = Ctor->getInheritedConstructor().getConstructor();
    if (!Ctor)
      return {E};
    bool IsSystem = System.isSystem(Ctor);
    if (!Construct->getNumArgs() || (!IsSystem && Ctor->isUserProvided()))
      return {};
    if (Ctor->isCopyOrMoveConstructor())
      return escapedValues(Construct->getArg(0));
    if (!IsSystem)
      return {};
    // A smart pointer adopts the raw pointer it is given, which its type
    // does not show; an aliasing one escapes where it is constructed.
    if (isSmartPointer(Ctor->getParent())) {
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

  /// \returns whether \p Construct constructs a smart pointer sharing the
  /// ownership another one has, but pointing to what a raw pointer it is
  /// given points to (`std::shared_ptr<T>(owner, p)`), which nothing keeps
  /// alive.
  static bool isAliasingConstruction(const CXXConstructExpr *Construct) {
    const CXXConstructorDecl *Ctor = Construct->getConstructor();
    if (!isSmartPointer(Ctor->getParent()) || Construct->getNumArgs() != 2)
      return false;
    return isSmartPointer(Construct->getArg(0)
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
      E = E->IgnoreParens();
      if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E)) {
        if (ICE->getCastKind() == CK_ArrayToPointerDecay)
          return classifyStorage(ICE->getSubExpr());
        if (ICE->getCastKind() == CK_NoOp || ICE->getCastKind() == CK_BitCast ||
            ICE->getCastKind() == CK_DerivedToBase ||
            ICE->getCastKind() == CK_UncheckedDerivedToBase ||
            ICE->getCastKind() == CK_ConstructorConversion) {
          E = ICE->getSubExpr();
          continue;
        }
        return StoreTarget::Other;
      }
      if (const auto *FE = dyn_cast<FullExpr>(E)) {
        E = FE->getSubExpr();
        continue;
      }
      if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E)) {
        E = MTE->getSubExpr();
        continue;
      }
      if (const auto *BTE = dyn_cast<CXXBindTemporaryExpr>(E)) {
        E = BTE->getSubExpr();
        continue;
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
    // An iterator a system function obtains from an object (not one the
    // link unit may define, which may return anything).
    if (const auto *Call = dyn_cast<CallExpr>(E)) {
      const FunctionDecl *Callee = Call->getDirectCallee();
      if (!Callee || !System.isSystem(Callee) ||
          System.mayBeDefinedElsewhere(*Callee))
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

  bool isOwnStorage(const Expr *E) const {
    return classifyStorage(E) == StoreTarget::Own;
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
    const CXXRecordDecl *RD = T->getAsCXXRecordDecl();
    if (RD && RD->isInStdNamespace() && RD->getIdentifier() &&
        llvm::is_contained({"span", "basic_string_view", "reference_wrapper"},
                           RD->getName()))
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
    if (llvm::any_of(RD->fields(), [&](const FieldDecl *F) {
          return F->getType()->isReferenceType() ||
                 (F->getType()->isRecordType() &&
                  holdsReferences(F->getType(), Depth + 1));
        }))
      return true;
    return llvm::any_of(RD->bases(), [&](const CXXBaseSpecifier &B) {
      return holdsReferences(B.getType(), Depth + 1);
    });
  }

  /// \returns whether what the level \p Level of \p E is about outlives any
  /// storage (Mechanism::StaticStorage): \p E is a pointer that is null or
  /// only points to objects of static storage duration, or a glvalue a
  /// reference is bound to that designates one.
  bool outlivesAnyStorage(const Expr *E, ValueLevel Level) const {
    switch (Level) {
    case ValueLevel::Pointer:
      return pointsToStaticStorage(E);
    case ValueLevel::Object:
      return designatesStaticStorage(E);
    case ValueLevel::Inner:
      return false;
    }
    llvm_unreachable("unknown ValueLevel");
  }

  bool pointsToStaticStorage(const Expr *E) const {
    E = getArgumentValue(E);
    if (E->isNullPointerConstant(Ctx, Expr::NPC_ValueDependentIsNotNull) ||
        isa<ObjCStringLiteral>(E))
      return true;
    if (const auto *CO = dyn_cast<ConditionalOperator>(E))
      return pointsToStaticStorage(CO->getTrueExpr()) &&
             pointsToStaticStorage(CO->getFalseExpr());
    if (const auto *BO = dyn_cast<BinaryOperator>(E);
        BO && BO->getOpcode() == BO_Comma)
      return pointsToStaticStorage(BO->getRHS());
    if (const auto *UO = dyn_cast<UnaryOperator>(E);
        UO && UO->getOpcode() == UO_AddrOf)
      return designatesStaticStorage(UO->getSubExpr());
    if (const auto *Cast = dyn_cast<CastExpr>(E)) {
      switch (Cast->getCastKind()) {
      case CK_NoOp:
      case CK_BitCast:
      case CK_DerivedToBase:
      case CK_UncheckedDerivedToBase:
      case CK_BaseToDerived:
        return pointsToStaticStorage(Cast->getSubExpr());
      case CK_ArrayToPointerDecay:
      case CK_FunctionToPointerDecay:
        return designatesStaticStorage(Cast->getSubExpr());
      default:
        return false;
      }
    }
    return false;
  }

  bool designatesStaticStorage(const Expr *E) const {
    E = getArgumentValue(E);
    if (isa<StringLiteral, PredefinedExpr>(E))
      return true;
    if (const auto *CL = dyn_cast<CompoundLiteralExpr>(E))
      return CL->isFileScope();
    if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E);
        ICE && (ICE->getCastKind() == CK_NoOp ||
                ICE->getCastKind() == CK_DerivedToBase ||
                ICE->getCastKind() == CK_UncheckedDerivedToBase))
      return designatesStaticStorage(ICE->getSubExpr());
    if (const auto *ME = dyn_cast<MemberExpr>(E))
      return ME->isArrow() ? pointsToStaticStorage(ME->getBase())
                           : designatesStaticStorage(ME->getBase());
    if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E))
      return pointsToStaticStorage(ASE->getBase());
    if (const auto *UO = dyn_cast<UnaryOperator>(E);
        UO && UO->getOpcode() == UO_Deref)
      return pointsToStaticStorage(UO->getSubExpr());
    if (const auto *DRE = dyn_cast<DeclRefExpr>(E)) {
      if (isa<FunctionDecl>(DRE->getDecl()))
        return true;
      const auto *VD = dyn_cast<VarDecl>(DRE->getDecl());
      return VD && VD->hasGlobalStorage() &&
             VD->getTLSKind() == VarDecl::TLS_None &&
             !VD->getType()->isReferenceType();
    }
    return false;
  }

  /// \returns whether \p RD is a standard smart pointer, which adopts the
  /// raw pointers it is given.
  static bool isSmartPointer(const CXXRecordDecl *RD) {
    return RD && RD->isInStdNamespace() && RD->getIdentifier() &&
           llvm::is_contained({"unique_ptr", "shared_ptr", "weak_ptr"},
                              RD->getName());
  }

  /// \returns whether storing a value of type \p Source into an object of
  /// type \p Holder may store it: \p Holder is that type, or a
  /// specialization of a class template one of whose type arguments (or of
  /// theirs) is (`std::vector<int *>` holds `int *`, `std::map<K, V>` a `V`;
  /// a smart pointer to T holds a `T *`), a pointer to a base class of it,
  /// or, not being a specialization, holds pointers at all. A stream
  /// (`std::basic_ostream<char>`) given a view to print holds none of it.
  bool mayHold(QualType Holder, QualType Source, unsigned Depth = 0) const {
    Holder = Holder.getCanonicalType().getUnqualifiedType();
    Source = Source.getNonReferenceType().getCanonicalType();
    if (const ArrayType *AT = Ctx.getAsArrayType(Source))
      Source = Ctx.getPointerType(AT->getElementType());
    Source = Source.getUnqualifiedType();
    if (Holder == Source)
      return true;
    // A pointer to a derived class converts to one to its base.
    if (Holder->isPointerType() && Source->isPointerType())
      if (const CXXRecordDecl *To = Holder->getPointeeCXXRecordDecl())
        if (const CXXRecordDecl *From = Source->getPointeeCXXRecordDecl();
            From && From->hasDefinition() && To->hasDefinition() &&
            From->isDerivedFrom(To))
          return true;
    const auto *Spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(
        Holder->getAsCXXRecordDecl());
    if (!Spec)
      return Depth == 0 && Indirection.count(Holder);
    bool Smart = isSmartPointer(Spec);
    bool Holds = false;
    forEachTypeArgument(Spec, [&](QualType Arg) {
      if (Holds || Depth >= 4)
        return;
      if (Smart) {
        if (const ArrayType *AT = Ctx.getAsArrayType(Arg))
          Arg = AT->getElementType();
        Holds = mayHold(Ctx.getPointerType(Arg), Source, Depth + 1);
        return;
      }
      Holds = mayHold(Arg, Source, Depth + 1);
    });
    return Holds;
  }

  /// \returns whether an object of type \p Holder may hold pointers it is
  /// given by a function that forwards its arguments to a constructor
  /// (`emplace_back(Args &&...)`): what it holds (its type arguments, for a
  /// specialization of a class template; else, itself) has levels of
  /// indirection.
  bool holdsPointers(QualType Holder) const {
    Holder = Holder.getCanonicalType().getUnqualifiedType();
    const auto *Spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(
        Holder->getAsCXXRecordDecl());
    if (!Spec)
      return Indirection.count(Holder);
    bool Holds = isSmartPointer(Spec);
    forEachTypeArgument(
        Spec, [&](QualType Arg) { Holds = Holds || Indirection.count(Arg); });
    return Holds;
  }

  /// \returns whether the parameter \p Index of \p Callee has a type
  /// deduced from its argument (`Args &&...`, `InputIt`), rather than one
  /// its class says (`const value_type &`).
  static bool isDeduced(const FunctionDecl &Callee, unsigned Index) {
    const FunctionTemplateDecl *Template = Callee.getPrimaryTemplate();
    if (!Template)
      return false;
    const FunctionDecl *Pattern = Template->getTemplatedDecl();
    unsigned N = Pattern->getNumParams();
    if (!N)
      return false;
    const ParmVarDecl *P = Pattern->getParamDecl(std::min(Index, N - 1));
    if (Index >= N && !P->isParameterPack())
      return false;
    return P->getType()->isDependentType();
  }

  /// What the template of an algorithm says an iterator parameter is for.
  enum class IteratorRole { Unknown, Input, Output };

  /// \returns what the parameter \p Index of \p Callee, a function template
  /// of a system header, is for, as the template parameter its type is
  /// names it (`_InputIterator`, `_OutputIterator`, `_Sent`, as the standard
  /// libraries name them): an input iterator is not written through, an
  /// output iterator passes nothing to store.
  static IteratorRole getIteratorRole(const FunctionDecl &Callee,
                                      unsigned Index) {
    const FunctionTemplateDecl *Template = Callee.getPrimaryTemplate();
    if (!Template)
      return IteratorRole::Unknown;
    const FunctionDecl *Pattern = Template->getTemplatedDecl();
    if (Index >= Pattern->getNumParams())
      return IteratorRole::Unknown;
    const auto *Param = Pattern->getParamDecl(Index)
                            ->getType()
                            .getNonReferenceType()
                            ->getAs<TemplateTypeParmType>();
    const IdentifierInfo *Name = Param ? Param->getIdentifier() : nullptr;
    if (!Name)
      return IteratorRole::Unknown;
    llvm::StringRef N = Name->getName();
    if (N.contains("Output") || N.contains("OutIt") || N.contains("OutIter"))
      return IteratorRole::Output;
    if (N.contains("Input") || N.contains("InIt") || N.contains("InIter") ||
        N.contains("Sent"))
      return IteratorRole::Input;
    return IteratorRole::Unknown;
  }

  /// \returns whether the function \p FD of a system header only looks
  /// objects up, in the object it is called on or in the ranges it is given
  /// (the non-modifying algorithms), storing nothing of what it is given.
  static bool isLookup(const FunctionDecl &FD) {
    return FD.getIdentifier() && llvm::is_contained({"find",
                                                     "find_if",
                                                     "find_if_not",
                                                     "find_end",
                                                     "find_first_of",
                                                     "adjacent_find",
                                                     "count",
                                                     "count_if",
                                                     "contains",
                                                     "mismatch",
                                                     "equal",
                                                     "is_permutation",
                                                     "search",
                                                     "search_n",
                                                     "lower_bound",
                                                     "upper_bound",
                                                     "equal_range",
                                                     "binary_search",
                                                     "includes",
                                                     "accumulate",
                                                     "reduce",
                                                     "inner_product",
                                                     "transform_reduce",
                                                     "min_element",
                                                     "max_element",
                                                     "minmax_element",
                                                     "all_of",
                                                     "any_of",
                                                     "none_of",
                                                     "for_each",
                                                     "for_each_n",
                                                     "distance",
                                                     "lexicographical_compare",
                                                     "is_sorted",
                                                     "is_sorted_until",
                                                     "is_heap",
                                                     "is_heap_until",
                                                     "is_partitioned",
                                                     "partition_point",
                                                     "starts_with",
                                                     "ends_with",
                                                     "erase",
                                                     "remove",
                                                     "compare",
                                                     "at"},
                                                    FD.getName());
  }

  /// \returns the type of what a pointer or an iterator of type \p T points
  /// to: the pointee, or what the `operator*` of an iterator class returns;
  /// null if \p T is neither.
  QualType elementType(QualType T) const {
    T = T.getNonReferenceType();
    if (T->isPointerType())
      return T->getPointeeType()->isFunctionType() ? QualType()
                                                   : T->getPointeeType();
    if (const CXXRecordDecl *RD = T->getAsCXXRecordDecl())
      for (const NamedDecl *D :
           RD->lookup(Ctx.DeclarationNames.getCXXOperatorName(OO_Star)))
        if (const auto *MD = dyn_cast<CXXMethodDecl>(D);
            MD && MD->getNumParams() == 0)
          return MD->getReturnType().getNonReferenceType();
    return QualType();
  }

  /// \returns the type of the elements of a range of type \p T: an array, or
  /// a class whose `begin()` returns an iterator; null otherwise.
  QualType rangeElementType(QualType T) const {
    T = T.getNonReferenceType();
    if (const ArrayType *AT = Ctx.getAsArrayType(T))
      return AT->getElementType();
    const CXXRecordDecl *RD = T->getAsCXXRecordDecl();
    if (!RD || !RD->hasDefinition())
      return QualType();
    for (const NamedDecl *D : RD->lookup(&Ctx.Idents.get("begin")))
      if (const auto *MD = dyn_cast<CXXMethodDecl>(D);
          MD && MD->getNumParams() == 0)
        return elementType(MD->getReturnType());
    return QualType();
  }

  /// \returns the levels of indirection of what a pointer or an iterator of
  /// type \p T points to (of everything \p T holds, if it is neither).
  unsigned elementLevels(QualType T) {
    QualType Element = elementType(T);
    return Indirection.count(Element.isNull() ? T : Element);
  }

  /// \returns whether a destination whose elements are of type \p Element
  /// (null: not known, as for an output iterator that inserts; `void`: an
  /// erased buffer) may store a value of type \p Source.
  bool mayStoreElement(QualType Element, QualType Iterator,
                       QualType Source) const {
    if (!Element.isNull() && Element->isVoidType())
      return true;
    if (!Element.isNull() && mayHold(Element, Source))
      return true;
    return !Iterator.isNull() && Iterator->isRecordType() &&
           mayHold(Iterator, Source);
  }

  /// \returns the declaration a pointer, an iterator or a range \p E is
  /// rooted in (the variable or field whose elements it designates), if one
  /// is seen: two arguments with the same root are the same range.
  static const Decl *rootOf(const Expr *E) {
    for (unsigned Depth = 0; Depth < 16; ++Depth) {
      E = E->IgnoreParenImpCasts();
      if (const auto *FE = dyn_cast<FullExpr>(E))
        E = FE->getSubExpr();
      else if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E))
        E = MTE->getSubExpr();
      else if (const auto *BTE = dyn_cast<CXXBindTemporaryExpr>(E))
        E = BTE->getSubExpr();
      else if (const auto *Construct = dyn_cast<CXXConstructExpr>(E);
               Construct && Construct->getNumArgs())
        E = Construct->getArg(0);
      else if (const auto *BO = dyn_cast<BinaryOperator>(E);
               BO && BO->isAdditiveOp())
        E = BO->getLHS()->getType()->isIntegerType() ? BO->getRHS()
                                                     : BO->getLHS();
      else if (const auto *UO = dyn_cast<UnaryOperator>(E);
               UO &&
               (UO->getOpcode() == UO_AddrOf || UO->getOpcode() == UO_Deref))
        E = UO->getSubExpr();
      else if (const auto *ASE = dyn_cast<ArraySubscriptExpr>(E))
        E = ASE->getBase();
      else if (const auto *MCE = dyn_cast<CXXMemberCallExpr>(E))
        E = MCE->getImplicitObjectArgument();
      else if (const auto *Call = dyn_cast<CallExpr>(E);
               Call && Call->getNumArgs())
        E = Call->getArg(0);
      else if (const auto *DRE = dyn_cast<DeclRefExpr>(E))
        return DRE->getDecl();
      else if (const auto *ME = dyn_cast<MemberExpr>(E))
        return ME->getMemberDecl();
      else
        return nullptr;
      if (!E)
        return nullptr;
    }
    return nullptr;
  }

  /// \returns the arguments of \p Callee, a function of a system header that
  /// keeps the pointers they are given past the call, or uses them in
  /// another thread, if it is one: the thread `pthread_create` starts (its
  /// argument), the work `dispatch_async_f` and the like run later (their
  /// context), the buffer `setvbuf` and `setbuf` give a stream, the value
  /// `pthread_setspecific` keeps for the thread, `dispatch_set_context` and
  /// `dispatch_queue_set_specific`, and everything `std::async` is given
  /// (the callable, with its captures, and the arguments it forwards). No
  /// attribute of the C headers says so.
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
    if (llvm::is_contained({"pthread_setspecific", "setvbuf", "setbuf",
                            "dispatch_async_f", "dispatch_barrier_async_f",
                            "dispatch_set_context"},
                           Name))
      return Indices{1};
    if (Name == "dispatch_after_f" || Name == "dispatch_group_async_f")
      return Indices{2};
    if (Name == "dispatch_queue_set_specific")
      return Indices{1, 2};
    return std::nullopt;
  }

  /// Adds the Escape obligations of the call \p Call of \p Callee, a
  /// function of a system header, which no summary says what it stores:
  ///  - of the arguments it keeps or runs elsewhere (getKeptArguments);
  ///  - of the arguments for its parameters declared `lifetime_capture_by`
  ///    (as Sema declares those of the standard containers that store
  ///    views) a target that is not storage of the contributor's own;
  ///  - of a block it is given for a parameter not declared `noescape`,
  ///    which it may call once it returns (as `dispatch_async` does);
  ///  - of what it is given to store into an object that is not storage of
  ///    the contributor's own, if the object may hold it:
  ///    - the object a member function that is not `const` is called on,
  ///      other than a lookup (`x.push_back(p)`, `o.emplace(p)`,
  ///      `a.store(p)`, `u.reset(p)`), and the argument for a non-const
  ///      lvalue reference parameter (`std::swap(g, p)`), which hold what
  ///      their type holds (mayHold; for a parameter whose type is deduced
  ///      from its argument, `emplace_back(Args &&...)`, anything if it
  ///      holds pointers at all, holdsPointers);
  ///    - for a free function that is not a lookup (an algorithm, a call
  ///      operator of a function object as `std::ranges::copy`), the
  ///      elements of a non-const pointer, iterator or range it is given
  ///      (`std::copy_if(a, b, out)`, `std::fill(f, l, v)`, `std::iota`),
  ///      which hold values of their element type;
  ///    the values its other parameters pass: by value (other than an object
  ///    of class type, an initializer list excepted), by reference (`const
  ///    T &`, `T &&`, `Args &&...`), the elements of a pointer, an iterator
  ///    (the first of a pair of them) or a range given to a free function,
  ///    or to a member function forwarding them (`insert(pos, b, e)`), and
  ///    the captures of a callable given to a free function whose call
  ///    returns pointers (`std::generate`); a C++ callable is otherwise
  ///    assumed to be called during the call, as the standard algorithms
  ///    do (see also `std::thread`). A range is not its own destination
  ///    (`std::sort(a, a + n)`). Each is charged at its argument, into the
  ///    object a member function is called on if that is the target.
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
    const auto *MD = dyn_cast<CXXMethodDecl>(&Callee);
    // A call operator that keeps nothing in its object is an algorithm.
    bool Free = !HasObject ||
                (MD && MD->getOverloadedOperator() == OO_Call && MD->isConst());
    bool Lookup = isLookup(Callee);
    // The objects it may store into: the argument, where it lands, the type
    // of the object (null for elements) or of its elements, and the range.
    struct Destination {
      unsigned Arg;
      StoreTarget Target;
      QualType Holder;
      QualType Element;
      QualType Iterator;
      const Decl *Root;
    };
    llvm::SmallVector<Destination, 4> Destinations;
    if (HasObject && MD && !Free && !MD->isConst() && !Info.Args.empty() &&
        !Lookup) {
      const Expr *Object = Info.Args.front();
      bool Pointer = Object->getType()->isPointerType();
      Destinations.push_back(
          {0, Pointer ? classifyPointee(Object) : classifyStorage(Object),
           Pointer ? Object->getType()->getPointeeType() : Object->getType(),
           QualType(), QualType(), rootOf(Object)});
    }
    auto ArgOf = [&](const ParmVarDecl *P) -> const Expr * {
      unsigned I = P->getFunctionScopeIndex() + HasObject;
      return I < Info.Args.size() ? Info.Args[I] : nullptr;
    };
    for (const ParmVarDecl *P : Callee.parameters()) {
      const Expr *Arg = ArgOf(P);
      if (!Arg)
        continue;
      unsigned ArgIndex = P->getFunctionScopeIndex() + HasObject;
      QualType T = P->getType();
      QualType Referee = T.getNonReferenceType();
      if (T->isLValueReferenceType() && !Referee.isConstQualified() &&
          !Referee->isFunctionType())
        Destinations.push_back({ArgIndex, classifyStorage(Arg), Referee,
                                QualType(), QualType(), rootOf(Arg)});
      if (!Free || Lookup ||
          getIteratorRole(Callee, P->getFunctionScopeIndex()) ==
              IteratorRole::Input)
        continue;
      // The elements of a non-const pointer, iterator or range.
      if (!T->isReferenceType() && !Referee.isNull()) {
        QualType Element = elementType(T);
        if (!Element.isNull() && !Element.isConstQualified() &&
            (!T->isPointerType() || Element->isVoidType() ||
             Indirection.count(Element)))
          Destinations.push_back({ArgIndex, classifyPointee(Arg), QualType(),
                                  Element, T, rootOf(Arg)});
      } else if (T->isReferenceType() && !Referee.isConstQualified()) {
        QualType Element = rangeElementType(Referee);
        if (!Element.isNull() && !Element.isConstQualified())
          Destinations.push_back({ArgIndex, classifyElements(Arg), QualType(),
                                  Element, QualType(), rootOf(Arg)});
      }
    }
    // Whether storing in what the argument \p I designates (the object, for
    // an implicit object argument that is a pointer) lets it escape.
    auto CapturedBy = [&](unsigned I) {
      if (I >= Info.Args.size())
        return StoreTarget::Other;
      const Expr *Target = Info.Args[I];
      if (I == 0 && HasObject && Target->getType()->isPointerType())
        return classifyPointee(Target);
      return classifyStorage(Target);
    };
    // Where a source of type \p Source given by argument \p ArgIndex, rooted
    // in \p Root, may be stored; \p Deduced if its parameter's type is.
    auto WorstTarget = [&](unsigned ArgIndex, const Decl *Root, QualType Source,
                           bool Deduced) {
      StoreTarget Worst = StoreTarget::Own;
      for (const Destination &D : Destinations) {
        if (D.Arg == ArgIndex || (Root && D.Root == Root))
          continue;
        bool Holds = D.Holder.isNull()
                         ? mayStoreElement(D.Element, D.Iterator, Source)
                         : mayHold(D.Holder, Source) ||
                               (Deduced && holdsPointers(D.Holder));
        if (Holds)
          Worst = std::max(Worst, D.Target);
      }
      return Worst;
    };
    const ParmVarDecl *Previous = nullptr;
    for (const ParmVarDecl *P : Callee.parameters()) {
      const Expr *Arg = ArgOf(P);
      QualType T = P->getType();
      // The end of a pair of iterators passes no other elements.
      bool Last = Previous && !T->isReferenceType() &&
                  Ctx.hasSameType(T, Previous->getType()) &&
                  !elementType(T).isNull();
      Previous = Last ? nullptr : P;
      if (!Arg || Last ||
          getIteratorRole(Callee, P->getFunctionScopeIndex()) ==
              IteratorRole::Output)
        continue;
      unsigned ArgIndex = P->getFunctionScopeIndex() + HasObject;
      SourceLocation Loc = Arg->getExprLoc();
      bool Deduced = isDeduced(Callee, P->getFunctionScopeIndex());
      if (P->hasAttr<LifetimeCaptureByAttr>()) {
        StoreTarget Worst = StoreTarget::Own;
        for (const auto *A : P->specific_attrs<LifetimeCaptureByAttr>())
          for (int Index : A->params())
            Worst = std::max(Worst, Index >= 0 ? CapturedBy(Index)
                                               : StoreTarget::Other);
        if (Worst != StoreTarget::Own)
          addEscapes(Arg, QualType(), Loc, Worst == StoreTarget::This);
        continue;
      }
      if (T->isBlockPointerType()) {
        if (!P->hasAttr<NoEscapeAttr>())
          addEscapes(Arg, QualType(), Loc);
        continue;
      }
      // The elements of a pointer or iterator, or of a range given to a free
      // function.
      QualType Element;
      if (!T->isReferenceType() && (Free || Deduced) &&
          (T->isRecordType() || T->isPointerType()))
        Element = elementType(T);
      else if (T->isReferenceType() && Free)
        Element = rangeElementType(T);
      // (A pointer to what holds no pointers passes no elements to store,
      // but may be a value to store, as `std::iota`'s or `reset`'s.)
      if (!Element.isNull() && !Element->isVoidType() &&
          Indirection.count(Element)) {
        StoreTarget Worst = WorstTarget(ArgIndex, rootOf(Arg), Element, true);
        if (Worst != StoreTarget::Own)
          for (unsigned L = 0, N = Indirection.count(Element); L < N; ++L)
            addValueObligation(ObligationCategory::Escape, Loc, Arg,
                               ValueLevel::Inner, Mechanism::None,
                               Worst == StoreTarget::This);
        continue;
      }
      if (!Element.isNull() && !T->isPointerType())
        continue;
      // A callable an algorithm calls to produce what it stores.
      if (Free && !T->isPointerType()) {
        if (const CXXRecordDecl *RD =
                T.getNonReferenceType()->getAsCXXRecordDecl();
            RD && RD->hasDefinition()) {
          QualType Result = callResultType(RD);
          if (!Result.isNull()) {
            if (Indirection.count(Result) &&
                WorstTarget(ArgIndex, nullptr, Result, false) !=
                    StoreTarget::Own)
              addEscapes(Arg, QualType(), Loc);
            continue;
          }
        }
      }
      // What passes a value to store.
      if (!T->isReferenceType() && T->isRecordType() &&
          !isa<CXXStdInitializerListExpr>(Arg->IgnoreImplicit()))
        continue;
      StoreTarget Worst = std::max(
          WorstTarget(ArgIndex, nullptr, Arg->getType(), Deduced),
          WorstTarget(ArgIndex, nullptr, T.getNonReferenceType(), false));
      if (Worst == StoreTarget::Own)
        continue;
      // An lvalue forwarded to what holds pointers, holding none itself, may
      // be kept by reference (`std::reference_wrapper`).
      bool ByReference =
          Deduced && T->isLValueReferenceType() && !levelsOf(Arg);
      addEscapes(Arg, ByReference ? T : QualType(), Loc,
                 Worst == StoreTarget::This);
    }
  }

  /// \returns what calling an object of class \p RD returns, if it is
  /// callable (a lambda, a function object; for a generic one, an
  /// instantiation of its call operator), or null.
  static QualType callResultType(const CXXRecordDecl *RD) {
    for (const Decl *D : RD->decls()) {
      if (const auto *MD = dyn_cast<CXXMethodDecl>(D);
          MD && MD->getOverloadedOperator() == OO_Call &&
          !MD->getReturnType()->isUndeducedType())
        return MD->getReturnType();
      if (const auto *FTD = dyn_cast<FunctionTemplateDecl>(D);
          FTD && FTD->getTemplatedDecl()->getOverloadedOperator() == OO_Call)
        for (const FunctionDecl *Spec : FTD->specializations())
          if (!Spec->getReturnType()->isUndeducedType())
            return Spec->getReturnType();
    }
    return QualType();
  }

  /// Where a builtin copies a buffer (getByteCopy). The standard algorithms
  /// are modeled as any system function (addSystemStoreEscapes).
  using BufferStore = ByteCopy;

  static std::optional<BufferStore> getBufferStore(const FunctionDecl &FD) {
    return getByteCopy(FD);
  }

  /// Adds the Escape obligations of the buffer or range copy \p Call (see
  /// getBufferStore), if where it copies is not storage of the contributor's
  /// own: one per level of indirection of the elements of the source
  /// (elementLevels of the pointer, before a conversion to `void *`).
  void addBufferStoreEscapes(const CallExpr *Call, const BufferStore &Store) {
    if (Store.Dest >= Call->getNumArgs())
      return;
    StoreTarget Target = classifyPointee(Call->getArg(Store.Dest));
    if (Target == StoreTarget::Own)
      return;
    bool IntoThis = Target == StoreTarget::This;
    if (Store.Source >= Call->getNumArgs())
      return;
    const Expr *Source = Call->getArg(Store.Source);
    unsigned Levels = elementLevels(withoutErasure(Source)->getType());
    for (unsigned L = 0; L < Levels; ++L)
      addValueObligation(ObligationCategory::Escape, Source->getExprLoc(),
                         Source, ValueLevel::Inner, Mechanism::None, IntoThis);
  }

  /// Adds the Escape obligations of the call \p Call that stores what it is
  /// given where no code of the link unit is charged for it (see
  /// UnsafetyScore.h):
  ///  - a buffer or range copy (getBufferStore);
  ///  - an assignment operator that is trivial, defaulted or of a system
  ///    header, of what it assigns, if the object it assigns is not storage
  ///    of the contributor's own (a user-provided one exports what it
  ///    stores in its `this`, ExportKind::Into);
  ///  - another function of a system header (addSystemStoreEscapes).
  void addCallEscapes(const CallExpr *Call) {
    const FunctionDecl *Callee = Call->getDirectCallee();
    if (!Callee || Call->isInstantiationDependent())
      return;
    if (std::optional<BufferStore> Store = getBufferStore(*Callee)) {
      addBufferStoreEscapes(Call, *Store);
      return;
    }
    bool IsSystem = System.isSystem(Callee);
    if (const auto *Op = dyn_cast<CXXOperatorCallExpr>(Call);
        Op && Op->getOperator() == OO_Equal && Op->getNumArgs() == 2) {
      const auto *MD = dyn_cast<CXXMethodDecl>(Callee);
      noteLocalAssignment(Op->getArg(0), Op->getArg(1));
      StoreTarget Target = classifyStorage(Op->getArg(0));
      if (MD && (IsSystem || MD->isTrivial() || MD->isDefaulted()) &&
          Target != StoreTarget::Own)
        addEscapes(Op->getArg(1), QualType(), Op->getOperatorLoc(),
                   Target == StoreTarget::This);
      return;
    }
    if (IsSystem)
      addSystemStoreEscapes(Call, *Callee);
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
  /// construct escapes (ExportKind::Into).
  void noteNotOwnConstructions(const Expr *E) {
    while (true) {
      E = E->IgnoreParens();
      if (const auto *FE = dyn_cast<FullExpr>(E))
        E = FE->getSubExpr();
      else if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E))
        E = MTE->getSubExpr();
      else if (const auto *BTE = dyn_cast<CXXBindTemporaryExpr>(E))
        E = BTE->getSubExpr();
      else if (const auto *ICE = dyn_cast<ImplicitCastExpr>(E);
               ICE && (ICE->getCastKind() == CK_NoOp ||
                       ICE->getCastKind() == CK_ConstructorConversion))
        E = ICE->getSubExpr();
      else
        break;
    }
    if (const auto *Construct = dyn_cast<CXXConstructExpr>(E)) {
      NotOwnConstructions.insert(Construct);
    } else if (const auto *ILE = dyn_cast<InitListExpr>(E)) {
      if (const InitListExpr *Semantic = ILE->getSemanticForm())
        ILE = Semantic;
      for (const Expr *Init : ILE->inits())
        if (Init)
          noteNotOwnConstructions(Init);
      if (ILE->hasArrayFiller())
        noteNotOwnConstructions(ILE->getArrayFiller());
    } else if (const auto *PLE = dyn_cast<CXXParenListInitExpr>(E)) {
      for (const Expr *Init : PLE->getInitExprs())
        noteNotOwnConstructions(Init);
    } else if (const auto *PLE = dyn_cast<ParenListExpr>(E)) {
      for (const Expr *Init : PLE->exprs())
        noteNotOwnConstructions(Init);
    }
  }

  /// \returns the origin of what the obligation \p V is about: the pointer,
  /// or the object a reference designates, at its outer level; what the
  /// value depends on (Derived) below it.
  static ParameterOrigin traceValueObligation(const ValueObligation &V,
                                              const ParameterOrigins &Origins) {
    switch (V.Level) {
    case ValueLevel::Pointer:
      return Origins.trace(V.Value);
    case ValueLevel::Object:
      return Origins.traceObject(V.Value);
    case ValueLevel::Inner: {
      ParameterOrigin O = Origins.trace(V.Value);
      O.downgrade();
      return O;
    }
    }
    llvm_unreachable("unknown ValueLevel");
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
    // operation counts too, but for the call whose own argument the
    // obligation is about: what the callee does with it once given it is the
    // callee's, as a known callee's own obligations are.
    struct Ending {
      const Expr *Call;
      llvm::SmallBitVector Params;
      /// The callee, if it is given the object for a `lifetimebound`
      /// parameter: it is trusted not to end it, when what the obligation
      /// is about is its result (ParameterOrigin::Via).
      const FunctionDecl *SparedBy;
    };
    std::optional<std::vector<Ending>> Endings;
    auto MayBeEnded = [&](unsigned Param, const Expr *ByCall,
                          const FunctionDecl *Via) {
      if (!Endings) {
        Endings.emplace();
        for (const ObjectEnding &E : findEndings(FD)) {
          // An object other than a pointer (a view, or one holding
          // pointers) may also end what its value depends on.
          ParameterOrigin O = Origins.trace(E.Object);
          if (!E.Object->getType()->isPointerType())
            O.join(Origins.traceObject(E.Object));
          if (!O.dependsOnCaller())
            continue;
          // `this` is numbered after the parameters.
          llvm::SmallBitVector Params(FD.getNumParams() + 1);
          for (unsigned I : O.Params.set_bits())
            if (I < Params.size())
              Params.set(I);
          const FunctionDecl *SparedBy = nullptr;
          if (E.Call) {
            lifetimes::FunctionCallInfo Info(E.Call);
            for (unsigned I = 0; I < Info.Args.size(); ++I)
              if (Info.Args[I]->IgnoreParens() == E.Object->IgnoreParens() &&
                  lifetimes::getTrackedArgInfo(Info.FD, Info.Args, I))
                SparedBy = Info.FD;
          }
          Endings->push_back({E.Call, std::move(Params), SparedBy});
        }
      }
      return llvm::any_of(*Endings, [&](const Ending &E) {
        return (!ByCall || E.Call != ByCall) &&
               E.Params.test(Param == ImplicitObjectParam ? FD.getNumParams()
                                                          : Param) &&
               !(Via && E.SparedBy == Via);
      });
    };
    // A coroutine may use its parameters after it first suspends, when the
    // caller's objects may have ended.
    bool Coroutine = isa_and_nonnull<CoroutineBodyStmt>(FD.getBody());
    auto Export = [&](size_t Index, const ParameterOrigin &Origin,
                      const Expr *ByCall = nullptr) {
      Obligation &O = Out.Obligations[Index];
      assert(isCallerOnly(O.Category) && "exporting what the callee checks");
      if (O.By != Mechanism::None || !O.Conditional.empty() ||
          !Origin.dependsOnCaller())
        return;
      // Only the parameters that may carry what the obligation is about. A
      // parameter declared `noescape` promises the callers that it does not
      // escape, but only a checked promise is kept: the whole-program step
      // charges its escapes in the body if every translation unit checked
      // it (FunctionDefinition::Annotations).
      ParameterOrigin From = Origin;
      for (unsigned I : Origin.Params.set_bits())
        if (!mayExportFor(FD, I, O.Category))
          From.Params.reset(I);
      if (From.Params.none() && !From.Closure)
        return;
      O.By = Mechanism::Exported;
      O.Param = getParam(From, FD);
      // What a call knows about its argument is about an address, or what a
      // view refers to: a value passed by value (an integer, a union) is
      // Opaque.
      O.Export = From.K == ParameterOrigin::Exact && O.Param &&
                         (*O.Param == ImplicitObjectParam ||
                          passesAddress(FD.getParamDecl(*O.Param)->getType()) ||
                          passesFields(FD.getParamDecl(*O.Param)->getType()) ||
                          isViewType(FD.getParamDecl(*O.Param)->getType()))
                     ? ExportKind::Argument
                     : ExportKind::Opaque;
      if (O.Category == ObligationCategory::Lifetime &&
          O.Export == ExportKind::Argument &&
          (Coroutine || MayBeEnded(*O.Param, ByCall, From.Via)))
        O.Export = ExportKind::Opaque;
      // An Argument export relying on the `lifetimebound` annotations of a
      // callee names it: the whole-program step makes it Opaque unless it
      // trusts them.
      if (O.Export == ExportKind::Argument && From.Via) {
        if (std::optional<EntityId> Trusted = trustUncheckedCallee(*From.Via))
          O.Trusts = Trusted;
        else
          O.Export = ExportKind::Opaque;
      }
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
    for (auto [Operand, Object, Index] : CastObligations)
      Export(Index, traceCastOperand(Operand, Object, Origins));
    for (auto [Member, Index] : UnionObligations)
      Export(Index, traceUnionObject(Member, FD, Origins));
    // The parameters some escape depends on, and those the score sees
    // escape for sure (see Checked annotations in UnsafetyScore.h).
    EscapingParams = llvm::SmallBitVector(FD.getNumParams());
    ViolatedParams = llvm::SmallBitVector(FD.getNumParams());
    auto NoteEscape = [&](size_t Index, const ParameterOrigin &Origin,
                          bool Definite) {
      const Obligation &O = Out.Obligations[Index];
      if (O.Category != ObligationCategory::Escape || O.By != Mechanism::None ||
          !Origin.dependsOnCaller())
        return;
      for (unsigned I : Origin.Params.set_bits())
        if (I < FD.getNumParams()) {
          EscapingParams.set(I);
          if (Definite)
            ViolatedParams.set(I);
        }
    };
    for (const ValueObligation &V : ValueObligations) {
      ParameterOrigin Origin = traceValueObligation(V, Origins);
      NoteEscape(V.Index, Origin, V.isDefinite());
      if (!V.IntoThis) {
        Export(V.Index, Origin, V.Call);
        continue;
      }
      // A store into the object a member function is called on is up to
      // where its callers have the object, whatever is stored.
      Obligation &O = Out.Obligations[V.Index];
      if (O.By == Mechanism::None && O.Conditional.empty() &&
          exportsForObject(&FD)) {
        O.By = Mechanism::Exported;
        O.Export = ExportKind::Into;
        O.Param = ImplicitObjectParam;
      }
    }
    for (auto [Index, Param, Level] : ParamEscapes) {
      ParameterOrigin O = ParameterOrigin::exact(Param, FD.getNumParams());
      if (Level == ValueLevel::Inner)
        O.downgrade();
      NoteEscape(Index, O, /*Definite=*/true);
      Export(Index, O);
    }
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
  /// numbered after them; see ParameterOrigin) may be exported for it. For
  /// `this`, Lifetime obligations are only exported by the accessors of a
  /// view (isViewAccessor).
  bool mayExportFor(const FunctionDecl &FD, unsigned I,
                    std::optional<ObligationCategory> C) const {
    if (I == FD.getNumParams())
      return exportsForObject(&FD) &&
             (!C || isExportedForObject(*C) ||
              (*C == ObligationCategory::Lifetime && isViewAccessor(&FD)));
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

  /// \returns the origin of what an unchecked cast converts: the value of
  /// its operand \p Operand (an integer parameter converted to a pointer is
  /// Derived from it), or, if \p Object (a cast to a reference type), the
  /// object it designates (reinterpreting the function's own copy of a
  /// parameter is not up to the caller).
  static ParameterOrigin traceCastOperand(const Expr *Operand, bool Object,
                                          const ParameterOrigins &Origins) {
    return Object ? Origins.traceObject(Operand) : Origins.trace(Operand);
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

  /// Records the annotations of the definition \p FD that the
  /// whole-program step trusts only if checked (see Checked annotations in
  /// UnsafetyScore.h): `noescape` written on the definition (which the
  /// analysis checks) of a parameter some escape depends on, or that a call
  /// forwards; violated if the score sees it escape for sure; and every
  /// `lifetimebound` of the definition (on a parameter, or on the implicit
  /// object parameter), which proofs in its callers may rely on. Once its
  /// obligations are exported and its calls recorded.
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
      CheckedAnnotation A;
      A.Kind = AnnotationKind::NoEscape;
      A.Param = I;
      std::optional<FileLocation> At = locate(P->getLocation());
      if (!At)
        At = FileLocation{Out.Definition->File, Out.Definition->Line,
                          Out.Definition->Column, Out.Definition->Expansion};
      A.At = {At->File, At->Line, At->Column, At->Expansion};
      A.Check = Lifetimes.checkNoEscape(FD, *P);
      if (ViolatedParams.test(I) && A.Check != AnnotationCheck::Fired)
        A.Check = AnnotationCheck::Violated;
      insertAnnotation(Annotations, A);
    }
    // `lifetimebound` on a parameter or on the implicit object parameter,
    // which the proofs of the callers may rely on (Mechanism::LifetimeBound,
    // or an Argument export that a call returning one of its parameters
    // makes).
    auto AddLifetimeBound = [&](unsigned Param, const Decl &Annotated,
                                SourceLocation Loc, const Attr &Written) {
      CheckedAnnotation A;
      A.Kind = AnnotationKind::LifetimeBound;
      A.Param = Param;
      std::optional<FileLocation> At = locate(Loc);
      if (!At)
        At = FileLocation{Out.Definition->File, Out.Definition->Line,
                          Out.Definition->Column, Out.Definition->Expansion};
      A.At = {At->File, At->Line, At->Column, At->Expansion};
      A.Check = Lifetimes.checkLifetimeBound(
          FD, Annotated,
          Written.isImplicit() ? SourceLocation() : Written.getLocation());
      insertAnnotation(Annotations, A);
    };
    // What a constructor is given for a `lifetimebound` parameter flows into
    // the object it constructs, which no proof relies on.
    if (isa<CXXConstructorDecl>(FD))
      return;
    for (const ParmVarDecl *P : FD.parameters())
      if (const auto *Written = P->getAttr<LifetimeBoundAttr>())
        AddLifetimeBound(P->getFunctionScopeIndex(), *P, P->getLocation(),
                         *Written);
    if (const auto *MD = dyn_cast<CXXMethodDecl>(&FD))
      if (const LifetimeBoundAttr *Written =
              lifetimes::getImplicitObjectParamLifetimeBoundAttr(MD))
        AddLifetimeBound(ImplicitObjectParam, *MD, MD->getLocation(), *Written);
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
  /// has no summary, in which case it is what it calls. A system function
  /// the link unit may define is both.
  void addImplicitCall(const FunctionDecl *Callee) {
    if (System.isSystem(Callee) || Callee->isImplicit()) {
      addSystemCall(Callee, {});
      if (!System.mayBeDefinedElsewhere(*Callee))
        return;
    }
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
        Args.push_back({Arg, Param->getFunctionScopeIndex(), Param->getType()});
    return Args;
  }

  /// Records the call \p Call at \p Loc, whose contract obligation has the
  /// ordinal \p Contract. Objective-C message sends are not calls recorded.
  /// The call of a system function the link unit may define is recorded as
  /// that of any function (and modeled as a system function): the
  /// obligations \p Library, [first, second) in Out.Obligations, which the
  /// model of the library charges at the call, only apply if the link unit
  /// does not define it (CallSite::IfUnresolved).
  void addCall(const CallExpr *Call, SourceLocation Loc,
               std::optional<unsigned> Contract,
               std::pair<size_t, size_t> Library) {
    if (Call->getBuiltinCallee() ||
        isa<CXXPseudoDestructorExpr>(Call->getCallee()->IgnoreParens()))
      return;
    const FunctionDecl *Callee = Call->getDirectCallee();
    PendingCall Pending;
    Pending.Call = Call;
    // The function whose parameters the arguments initialize.
    const FunctionDecl *Signature = Callee;
    CallKind Kind;
    bool IsSystem = false;
    if (!Callee) {
      Kind = CallKind::Indirect;
    } else if (isTypeErasedCall(Callee)) {
      Kind = CallKind::Indirect;
      Callee = nullptr;
    } else {
      IsSystem = System.isSystem(Callee);
      if (IsSystem) {
        addSystemCall(Callee,
                      llvm::ArrayRef(Call->getArgs(), Call->getNumArgs()), Loc);
        if (!System.mayBeDefinedElsewhere(*Callee))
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
      // The overrides of a system method are called where no call shows it
      // (overridesSystemMethod).
      if (const auto *MD = dyn_cast<CXXMethodDecl>(Callee);
          MD && MD->isVirtual() && !IsSystem)
        Callee = resolveVirtual(Call, MD, Kind);
    }

    llvm::SmallVector<ChargedArgument, 4> Charged;
    // The declaration of a callee the link unit may not define whose result
    // it declares non-null.
    const FunctionDecl *NonNullResult = nullptr;
    if (Kind == CallKind::Indirect) {
      if (!isa<BlockExpr>(
              Call->getCallee()->IgnoreParenImpCasts()->IgnoreImplicit())) {
        Charged =
            Signature
                ? getIndirectArguments(Call, getArguments(Call, *Signature),
                                       nullptr)
                : getIndirectArguments(Call, getPendingIndirectArguments(Call),
                                       getCalleePrototype(Call));
        // No return of the callee converts to the non-null result its type
        // declares: the call is charged it, unless it names the declaration
        // holding the pointer, whose annotation is then trusted. (A
        // type-erased callable's result is only `_Nonnull` by instantiating
        // a system template, which is not trusted.)
        if (!Signature && declaresNonNullResult(Call)) {
          const DeclaratorDecl *Holder = getCalleeHolder(Call);
          addTrustedNonNullResult(
              Loc,
              Holder ? trustUnchecked(Holder, /*Holder=*/true) : std::nullopt);
        }
      }
    } else if (!IsSystem && mayBeUnresolved(*Callee)) {
      Charged = getUnresolvedArguments(Call, *Signature);
      if (declaresNonNullResult(Call, Signature))
        NonNullResult = Signature;
    }
    // A call of a function that exports nothing, and may do nothing with its
    // arguments that is charged, does not matter.
    if (Kind != CallKind::Indirect && Kind != CallKind::Virtual && !Contract &&
        !mayExport(Callee) && Library.first == Library.second &&
        !NonNullResult && llvm::none_of(Charged, [&](const ChargedArgument &A) {
          return argumentLevels(A) != 0;
        }))
      return;

    if (Signature) {
      Pending.Args = getArguments(Call, *Signature);
      if (lifetimes::FunctionCallInfo Info(Call);
          exportsForObject(Signature) &&
          lifetimes::hasImplicitObjectArg(*Signature) && !Info.Args.empty()) {
        Pending.Object = Info.Args.front();
        Pending.StoresIntoObject = !cast<CXXMethodDecl>(Signature)->isConst();
      }
    } else {
      Pending.Args = getPendingIndirectArguments(Call);
    }
    addCallSiteWithArguments(Kind, Callee, Loc, Contract, std::move(Pending),
                             Charged, Library, NonNullResult);
  }

  /// Adds the Null obligation, at \p Loc, of the result of a call that a
  /// declaration of code the link unit does not have says is non-null:
  /// decided by trusting it if it is \p Trusted (see Annotations outside the
  /// link unit in UnsafetyScore.h), unsafe otherwise.
  void addTrustedNonNullResult(SourceLocation Loc,
                               std::optional<EntityId> Trusted) {
    if (add(ObligationCategory::Null, Loc,
            Trusted ? Mechanism::UncheckedAnnotation : Mechanism::None))
      Out.Obligations.back().Trusts = Trusted;
  }

  /// \returns whether the type of what \p Call calls, or its declaration
  /// \p Callee if known, says that its result is a non-null object pointer
  /// (`_Nonnull`, `returns_nonnull`), which code using it then trusts.
  static bool declaresNonNullResult(const CallExpr *Call,
                                    const FunctionDecl *Callee = nullptr) {
    return Call->getType()->isObjectPointerType() &&
           (NullabilityModel::isNonNullPointer(Call->getType()) ||
            (Callee && Callee->hasAttr<ReturnsNonNullAttr>()));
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

  /// Records the call (see addCallSite) and the obligations of what its
  /// callee, if it is not known, may do with the arguments \p Charged
  /// (addArgumentObligations): those of the caller for an indirect call,
  /// which no summary can say anything about; otherwise, the callee may have
  /// no definition in the link unit, those of the call, charged only if the
  /// whole-program step finds none (CallSite::IfUnresolved), as are those
  /// \p Library the model of the library charged at the call of a system
  /// function the link unit may define (see addCall). Unless the call is
  /// recorded, those stay the contributor's. If \p NonNullResult, the
  /// declaration of the callee says that the result of the call is
  /// non-null: one Null obligation, which only applies if no definition
  /// converting what it returns is in the link unit, trusting the
  /// declaration (addTrustedNonNullResult).
  void addCallSiteWithArguments(CallKind Kind, const FunctionDecl *Callee,
                                SourceLocation Loc,
                                std::optional<unsigned> Contract,
                                PendingCall Pending,
                                llvm::ArrayRef<ChargedArgument> Charged,
                                std::pair<size_t, size_t> Library = {0, 0},
                                const FunctionDecl *NonNullResult = nullptr) {
    assert((Charged.empty() || Library.first == Library.second) &&
           "a system function is charged what the library model says");
    const Expr *Call = Pending.Call;
    size_t Before = PendingCalls.size();
    addCallSite(Kind, Callee, Loc, Contract, std::move(Pending));
    if (Kind == CallKind::Indirect) {
      addArgumentObligations(Call, Charged);
      return;
    }
    if (PendingCalls.size() == Before)
      return;
    PendingCall &Recorded = PendingCalls.back();
    std::tie(Recorded.UnresolvedBegin, Recorded.UnresolvedEnd) = Library;
    // Obligations of an unresolved call only exist with the call.
    if (Charged.empty() && !NonNullResult)
      return;
    Recorded.UnresolvedBegin = Out.Obligations.size();
    bool Saved = InUnresolved;
    InUnresolved = true;
    addArgumentObligations(Call, Charged);
    if (NonNullResult)
      addTrustedNonNullResult(Loc, trustUncheckedCallee(*NonNullResult));
    InUnresolved = Saved;
    Recorded.UnresolvedEnd = Out.Obligations.size();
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

  /// Records the construction \p Construct, whose contract obligation has the
  /// ordinal \p Contract, as addCall records a call (with \p Library).
  void addConstruction(const CXXConstructExpr *Construct,
                       std::optional<unsigned> Contract,
                       std::pair<size_t, size_t> Library) {
    const CXXConstructorDecl *Ctor = getConstructorCalled(Construct);
    if (!Ctor)
      return;
    bool IsSystem = System.isSystem(Ctor);
    if (IsSystem) {
      addSystemCall(
          Ctor, llvm::ArrayRef(Construct->getArgs(), Construct->getNumArgs()),
          Construct->getExprLoc());
      if (!System.mayBeDefinedElsewhere(*Ctor))
        return;
    }
    if (Ctor->isImplicit()) {
      // An implicit constructor has no summary: its calls are made here.
      if (!Ctor->isTrivial())
        addImplicitConstructorCalls(Ctor, Construct, 0);
      return;
    }
    if (Ctor->isTrivial())
      return;
    llvm::SmallVector<ChargedArgument, 4> Charged;
    if (!IsSystem && mayBeUnresolved(*Ctor))
      Charged = getUnresolvedArguments(Construct, *Ctor);
    if (!Contract && !mayExport(Ctor) && Library.first == Library.second &&
        llvm::none_of(Charged, [&](const ChargedArgument &A) {
          return argumentLevels(A) != 0;
        }))
      return;
    PendingCall Pending;
    Pending.Call = Construct;
    Pending.Args = getArguments(Construct, *Ctor);
    Pending.ConstructsThis = ThisConstructions.contains(Construct);
    Pending.Constructs = Construct;
    addCallSiteWithArguments(CallKind::Constructor, Ctor,
                             Construct->getExprLoc(), Contract,
                             std::move(Pending), Charged, Library);
  }

  /// Records at the construction \p Outer the constructions the initializers
  /// of the implicit constructor \p Ctor make (of the bases and members of
  /// the object \p Outer constructs), but not those of default member
  /// initializers, which are the class's. What they are given is not known
  /// here.
  void addImplicitConstructorCalls(const CXXConstructorDecl *Ctor,
                                   const CXXConstructExpr *Outer,
                                   unsigned Depth) {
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
          const CXXConstructorDecl *Inner = Construct->getConstructor();
          bool IsSystem = Inner && System.isSystem(Inner);
          if (IsSystem)
            addSystemCall(Inner, {}, Loc);
          if (IsSystem && !System.mayBeDefinedElsewhere(*Inner)) {
            // Modeled as a system function only.
          } else if (Inner && Inner->isImplicit()) {
            if (!Inner->isTrivial())
              addImplicitConstructorCalls(Inner, Outer, Depth + 1);
          } else if (Inner && mayExport(Inner)) {
            PendingCall Pending;
            Pending.Call = Construct;
            Pending.ConstructsThis = ThisConstructions.contains(Outer);
            Pending.Constructs = Outer;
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

  /// Moves the obligations of the unresolved calls of the contributor, now
  /// decided and exported as any of its obligations, to the calls
  /// (CallSite::IfUnresolved).
  void moveUnresolvedObligations() {
    std::vector<bool> Moved(Out.Obligations.size());
    bool Any = false;
    for (const PendingCall &Call : PendingCalls) {
      std::vector<Obligation> &To = Out.Calls[Call.Index].IfUnresolved;
      for (size_t I = Call.UnresolvedBegin; I < Call.UnresolvedEnd; ++I) {
        To.push_back(std::move(Out.Obligations[I]));
        Moved[I] = Any = true;
      }
      llvm::sort(To, [](const Obligation &L, const Obligation &R) {
        return std::tie(L.File, L.Line, L.Column, L.Expansion, L.Ordinal,
                        L.Category) < std::tie(R.File, R.Line, R.Column,
                                               R.Expansion, R.Ordinal,
                                               R.Category);
      });
    }
    if (!Any)
      return;
    size_t Kept = 0;
    for (size_t I = 0; I < Out.Obligations.size(); ++I) {
      if (Moved[I])
        continue;
      if (Kept != I)
        Out.Obligations[Kept] = std::move(Out.Obligations[I]);
      ++Kept;
    }
    Out.Obligations.resize(Kept);
  }

  /// Records what the calls of the contributor, in the body of \p FD if it
  /// is a function, know about their arguments, where they are made.
  void finishCalls(const FunctionDecl *FD, const LifetimeProofs *Proven,
                   const ParameterOrigins &Origins) {
    // The parameter of FD (ImplicitObjectParam for `this`) whose exports an
    // argument with the origin From forwards, if any.
    moveUnresolvedObligations();
    auto Forwarded = [&](const ParameterOrigin &From) {
      std::optional<unsigned> Param;
      // What a callee returns is not forwarded: what the call decides about
      // it cannot record the trust in its `lifetimebound` annotations.
      if (FD && From.K == ParameterOrigin::Exact && !From.Via &&
          mayExportFor(*FD, *From.getParam(), std::nullopt))
        Param = getParam(From, *FD);
      return Param;
    };
    for (const PendingCall &Call : PendingCalls) {
      CallSite &Site = Out.Calls[Call.Index];
      // What an indirect call knows about its arguments decides the
      // obligations of the caller about them (addArgumentObligations).
      if (Site.Kind == CallKind::Indirect)
        continue;
      for (const PendingArgument &Arg : Call.Args) {
        CallArgument A{Arg.Param};
        if (isPointerLike(Arg.ParamType)) {
          if (Proven && Proven->Arguments.contains(Arg.Arg))
            A.Lifetime = Mechanism::LifetimeSafety;
          else if (Arg.ParamType->isObjectPointerType() &&
                   pointsToStaticStorage(Arg.Arg))
            A.Lifetime = Mechanism::StaticStorage;
          else if (FD && !Call.EmittedElsewhere &&
                   Arg.ParamType->isObjectPointerType())
            SaferCpp.decideArgument(*FD, Call.Call, Arg.Arg, Arg.ParamType,
                                    Call.FullExpression, A);
        } else if (isViewType(Arg.ParamType)) {
          // A view that is an aggregate is also decided by its fields.
          A.Lifetime = decideView(Proven, Arg.Arg);
          if (A.Lifetime == Mechanism::None && Proven &&
              passesFields(Arg.ParamType))
            A.Lifetime = decideFields(*Proven, Arg.Arg);
        } else if (Proven && passesFields(Arg.ParamType)) {
          A.Lifetime = decideFields(*Proven, Arg.Arg);
        }
        // An object pointer passed, or an object a reference designates,
        // that outlives any storage decides the callee's escapes of it; a
        // pointer a reference designates may change.
        if (Arg.ParamType->isObjectPointerType()
                ? outlivesAnyStorage(Arg.Arg, ValueLevel::Pointer)
                : Arg.ParamType->isReferenceType() &&
                      !Arg.ParamType.getNonReferenceType()->isPointerType() &&
                      outlivesAnyStorage(Arg.Arg, ValueLevel::Object))
          A.Escape = Mechanism::StaticStorage;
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
        if (mayCarry(Arg.ParamType, Ctx))
          A.Forwards = Forwarded(traceArgument(Arg, Origins));
        if (A.Lifetime != Mechanism::None || !A.Conditional.empty() ||
            A.Escape != Mechanism::None || A.Into != Mechanism::None ||
            A.Forwards)
          Site.Arguments.push_back(std::move(A));
      }
      // The object a method is called on, or a constructor constructs, is
      // only recorded when it is the caller's own `this` (or the object a
      // pointer parameter points to, a reference parameter designates), or
      // storage of the caller's own (a local variable, a temporary; not a
      // variable of static storage duration, nor what `new` allocates).
      std::optional<unsigned> Object;
      bool IntoOwn = false;
      Mechanism ObjectLifetime = Mechanism::None;
      if (Call.ConstructsThis && FD && exportsForObject(FD)) {
        Object = ImplicitObjectParam;
      } else if (Call.Object && isViewObject(Call)) {
        // What an accessor of a view exports about the object is about the
        // pointer the view holds (isViewAccessor), as for a pointer argument.
        Object = Forwarded(Origins.trace(Call.Object));
        ObjectLifetime = decideView(Proven, Call.Object);
      } else if (Call.Object) {
        bool Pointer = Call.Object->getType()->isPointerType();
        Object = Forwarded(Pointer ? Origins.trace(Call.Object)
                                   : Origins.traceObject(Call.Object));
        IntoOwn = Call.StoresIntoObject &&
                  (Pointer ? classifyPointee(Call.Object)
                           : classifyStorage(Call.Object)) == StoreTarget::Own;
      } else if (Call.Constructs) {
        IntoOwn = !Call.ConstructsThis &&
                  !NotOwnConstructions.contains(Call.Constructs);
      }
      if (Object || IntoOwn || ObjectLifetime != Mechanism::None) {
        CallArgument A{ImplicitObjectParam};
        A.Forwards = Object;
        A.Lifetime = ObjectLifetime;
        if (IntoOwn)
          A.Into = Mechanism::OwnStorage;
        Site.Arguments.push_back(std::move(A));
      }
    }
  }

  /// \returns whether the object of \p Call is a view (not a pointer to one)
  /// that a const member function is called on: an accessor of it, if the
  /// view is of the scored code (isViewAccessor).
  static bool isViewObject(const PendingCall &Call) {
    return Call.Object && !Call.StoresIntoObject &&
           isViewType(Call.Object->getType());
  }

  /// \returns what decides the Lifetime exports for the view \p View, an
  /// argument passed by value or the object of an accessor: LifetimeSafety
  /// if it is proven, as a pointer argument is (\p Proven), StaticStorage if
  /// it only views static storage (viewsStaticStorage).
  Mechanism decideView(const LifetimeProofs *Proven, const Expr *View) const {
    if (Proven && Proven->Arguments.contains(View))
      return Mechanism::LifetimeSafety;
    return viewsStaticStorage(View) ? Mechanism::StaticStorage
                                    : Mechanism::None;
  }

  /// \returns whether the view \p E only views static storage: a view of the
  /// standard library constructed from a pointer to static storage, an array
  /// of static storage (a string literal) or another such view. The
  /// constructors of the library view what they are given.
  bool viewsStaticStorage(const Expr *E) const {
    while (true) {
      E = E->IgnoreParens();
      if (const auto *Full = dyn_cast<FullExpr>(E))
        E = Full->getSubExpr();
      else if (const auto *MTE = dyn_cast<MaterializeTemporaryExpr>(E))
        E = MTE->getSubExpr();
      else if (const auto *BTE = dyn_cast<CXXBindTemporaryExpr>(E))
        E = BTE->getSubExpr();
      else if (const auto *Cast = dyn_cast<ImplicitCastExpr>(E);
               Cast && (Cast->getCastKind() == CK_NoOp ||
                        Cast->getCastKind() == CK_ConstructorConversion))
        E = Cast->getSubExpr();
      else
        break;
    }
    const auto *Construct = dyn_cast<CXXConstructExpr>(E);
    if (!Construct || Construct->getNumArgs() == 0 ||
        !isViewType(Construct->getType()) ||
        !Construct->getConstructor()->getParent()->isInStdNamespace() ||
        !System.isSystem(Construct->getConstructor()))
      return false;
    const Expr *Arg = Construct->getArg(0);
    if (isViewType(Arg->getType()))
      return viewsStaticStorage(Arg);
    if (Arg->getType()->isPointerType())
      return pointsToStaticStorage(Arg);
    return Arg->getType()->isArrayType() && designatesStaticStorage(Arg);
  }

  /// \returns what decides the Lifetime exports for a by-value argument
  /// \p Arg of class type, whose pointer fields an Argument export is about:
  /// LifetimeSafety if every pointer its fields are initialized with (a
  /// braced list, or a local variable initialized by one) is proven, or is
  /// null or static storage, and one is proven; StaticStorage if all are
  /// null or static storage.
  Mechanism decideFields(const LifetimeProofs &Proven, const Expr *Arg) const {
    auto It = Proven.Aggregates.find(Arg);
    if (It == Proven.Aggregates.end())
      return Mechanism::None;
    bool AnyProven = false;
    for (auto [Init, IsProven] : It->second) {
      if (IsProven)
        AnyProven = true;
      else if (!isa<ImplicitValueInitExpr>(Init->IgnoreParenImpCasts()) &&
               !pointsToStaticStorage(Init))
        return Mechanism::None;
    }
    return AnyProven ? Mechanism::LifetimeSafety : Mechanism::StaticStorage;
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
  /// the view (`p->front()`), nothing decides it.
  void addViewAccess(const Expr *Site, const Expr *View, SourceLocation Loc) {
    if (!add(ObligationCategory::Lifetime, Loc) ||
        View->getType()->isPointerType() || EmittedElsewhere)
      return;
    FullExpressionOf[Site] = FullExpression;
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
  /// collected declares itself (see Mechanism::OwnerInvariant), unless the
  /// function may make it null (NulledFields). Code emitted elsewhere
  /// (blocks) may run once the object is gone.
  const FieldDecl *getOwnField(const Expr *E) const {
    if (!Owner || EmittedElsewhere)
      return nullptr;
    const FieldDecl *Field = getFieldOfThis(E, *Owner);
    return Field && !NulledFields.contains(Field) ? Field : nullptr;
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
    O.Ordinal =
        InUnresolved
            ? UnresolvedOrdinalBase +
                  UnresolvedOrdinals[{O.Category, O.File, O.Line, O.Column,
                                      O.Expansion}]++
            : Ordinals[{O.Category, O.File, O.Line, O.Column, O.Expansion}]++;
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
    llvm::StringRef Path = getPath(FID);
    auto [PathIt, NewPath] = PathIndices.try_emplace(Path, Files.size());
    if (NewPath)
      Files.push_back(Path.str());
    return It->second = PathIt->second;
  }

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

  ASTContext &Ctx;
  const SourceManager &SM;
  TrapOracle &Traps;
  LibraryChecks &Library;
  SafeBuffersModel &SafeBuffers;
  LifetimeSafetyModel &Lifetimes;
  SaferCppModel &SaferCpp;
  SystemCodeScanner &System;
  NullabilityModel &Nullability;
  IndirectionCounter &Indirection;
  llvm::function_ref<std::optional<EntityId>(const NamedDecl *)> AddEntity;
  /// Whether code generation assumes the strict aliasing rules.
  bool StrictAliasing;
  UnsafetyScoreEntitySummary &Out;
  const NamedDecl *Root = nullptr;
  /// How the contributor sees the declarations it uses (see
  /// UnsafetyScoreEntitySummary::Views).
  std::set<NullabilityView> Views;
  /// See UnsafetyScoreEntitySummary::OpenNonNull.
  std::set<DeclarationLocation> OpenNonNull;
  /// See UnsafetyScoreEntitySummary::TrustedDeclarations: those trusted,
  /// some of which no obligation kept may trust (see finish).
  std::set<TrustedDeclaration> TrustedDeclarations;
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
  /// The fields of the owner class the current contributor may make null
  /// (findNulledFields), which it is not trusted for.
  llvm::DenseSet<const FieldDecl *> NulledFields;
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
  /// The Cast obligations of the current contributor: what the cast
  /// converts, whether that is the object it designates (traceCastOperand),
  /// and the index of the obligation.
  std::vector<std::tuple<const Expr *, bool, size_t>> CastObligations;
  /// The casts an explicit cast is made of.
  llvm::DenseSet<const CastExpr *> ExplicitCastSteps;
  /// The Union obligations of the current contributor: the member read (a
  /// member access, or `.*` or `->*`), and the index of the obligation.
  std::vector<std::pair<const Expr *, size_t>> UnionObligations;
  /// The obligations of the current contributor about the arguments of
  /// indirect calls and about what escapes.
  std::vector<ValueObligation> ValueObligations;
  /// The parameters of the function being exported that an Escape
  /// obligation depends on, and those of them the score sees escape for
  /// sure (ValueObligation::isDefinite).
  llvm::SmallBitVector EscapingParams;
  llvm::SmallBitVector ViolatedParams;
  std::vector<IndirectArgument> IndirectArguments;
  /// The Escape obligations of a coroutine's parameters, which its frame
  /// keeps: the index of the obligation, the parameter, and the level.
  std::vector<std::tuple<size_t, unsigned, ValueLevel>> ParamEscapes;
  /// The values the current contributor returns, and what it assigns to
  /// each of its local variables (addReturnedClosureEscapes).
  std::vector<const Expr *> ReturnedValues;
  llvm::DenseMap<const VarDecl *, llvm::SmallVector<const Expr *, 1>>
      LocalAssignments;
  /// The constructions of objects that are not storage of the current
  /// contributor's own (noteNotOwnConstructions).
  llvm::DenseSet<const CXXConstructExpr *> NotOwnConstructions;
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
  /// The paths of the files the file indices of Out refer to (the entities
  /// of Out.Files once it is added).
  std::vector<std::string> Files;
  llvm::DenseMap<FileID, std::string> Paths;
  llvm::DenseMap<SourceLocation::UIntTy, uint64_t> ExpansionKeys;
  llvm::StringMap<unsigned> PathIndices;
  llvm::DenseMap<
      std::tuple<ObligationCategory, unsigned, unsigned, unsigned, uint64_t>,
      unsigned>
      Ordinals;
  /// Likewise, for the obligations of unresolved calls, numbered apart from
  /// UnresolvedOrdinalBase on (CallSite::IfUnresolved).
  llvm::DenseMap<
      std::tuple<ObligationCategory, unsigned, unsigned, unsigned, uint64_t>,
      unsigned>
      UnresolvedOrdinals;
  /// Whether the obligations added are those of an unresolved call.
  bool InUnresolved = false;
  llvm::DenseMap<std::tuple<unsigned, unsigned, unsigned, uint64_t>, unsigned>
      CallOrdinals;
};

class UnsafetyScoreExtractor final : public TUSummaryExtractor {
public:
  using TUSummaryExtractor::TUSummaryExtractor;

private:
  void HandleTranslationUnit(ASTContext &Ctx) override {
    const SourceManager &SM = Ctx.getSourceManager();
    // The roots the compilation implies, and those the project trusts.
    std::vector<SystemRoot> Derived;
    if (const Preprocessor *PP = SummaryBuilder.getPreprocessor())
      Derived = getDefaultSystemRoots(
          PP->getHeaderSearchInfo().getHeaderSearchOpts(), SM.getFileManager());
    SystemRoots Roots(SM, std::move(Derived), getOptions().UnsafetySystemRoots);
    TrapOracle Traps(Ctx, SummaryBuilder.getCodeGenOptions());
    // Without code generation options, clang's default.
    const CodeGenOptions *CodeGenOpts = SummaryBuilder.getCodeGenOptions();
    bool StrictAliasing = !CodeGenOpts || !CodeGenOpts->RelaxedAliasing;
    LibraryChecks Library(Ctx, Roots);
    SafeBuffersModel SafeBuffers(Ctx, SummaryBuilder.getPreprocessor());
    LifetimeSafetyModel Lifetimes(Ctx);
    SaferCppModel SaferCpp(Ctx, Roots);
    SystemCodeScanner System(Roots);
    NullabilityModel Nullability(Ctx, Roots);
    IndirectionCounter Indirection(Ctx);
    // As extractAndAddSummaries (SSAFAnalysesCommon.h; keep the two in sync),
    // but for the views (see TranslationUnitFacts::Views): each summary that
    // would be added with all of its views gives them to the translation
    // unit, and keeps those that declare something non-null. A summary left
    // with nothing (not even a definition) has no entity of its own, yet
    // still claims its name, as it did with its views. (A hook in
    // extractAndAddSummaries would have to run after its duplicate check,
    // which creates the entity.)
    llvm::MapVector<const NamedDecl *, std::vector<const NamedDecl *>>
        Contributors;
    // System code is not the code being scored.
    findContributors(Ctx, getOptions(), Contributors,
                     /*ExtractFromSystemHeaders=*/false,
                     [&](const Decl *D) { return Roots.isSystem(D); });
    std::set<EntityName> Claimed;
    std::set<NullabilityView> Views;
    for (const auto &[Canonical, Decls] : Contributors) {
      // Templates are skipped, but their instantiations are handled.
      if (Decls[0]->isTemplated())
        continue;
      auto Summary = std::make_unique<UnsafetyScoreEntitySummary>();
      auto AddEntity = [this](const NamedDecl *D) { return addEntity(D); };
      ObligationCollector Collector(Ctx, Traps, Library, SafeBuffers, Lifetimes,
                                    SaferCpp, System, Nullability, Indirection,
                                    AddEntity, StrictAliasing, *Summary);
      for (const NamedDecl *D : Decls)
        Collector.collect(D);
      Collector.finish();
      if (Summary->empty())
        continue;
      std::optional<EntityName> Name = getEntityName(Decls[0]);
      if (!Name) {
        logWarningFromError(makeEntityNameErr(Ctx, Decls[0]));
        continue;
      }
      if (!Claimed.insert(*Name).second) {
        logWarningFromError(makeErrAtNode(
            Ctx, Decls[0], "dropping duplicate %s summary for entity %s",
            UnsafetyScoreEntitySummary::Name.str().c_str(),
            Decls[0]->getNameAsString().c_str()));
        continue;
      }
      for (const NullabilityView &V : Summary->Views)
        Views.insert({V.Decl, V.Shape});
      llvm::erase_if(Summary->Views,
                     [](const NullabilityView &V) { return !V.At; });
      // A definition kept for its views still tells the whole-program step
      // that the link unit defines the function.
      if (Summary->empty() && !Summary->Definition)
        continue;
      if (std::optional<EntityId> Id = addEntity(Decls[0])) {
        for (const std::string &Path : Collector.getFiles())
          Summary->Files.push_back(addFileEntity(Path));
        SummaryBuilder.addSummary(*Id, std::move(Summary));
      }
    }
    // What the translation unit records once, even if it has no contributor
    // (all its code may be system code).
    auto Marker = std::make_unique<UnsafetyScoreEntitySummary>();
    Marker->TranslationUnit.emplace();
    llvm::append_range(Marker->TranslationUnit->SystemRoots, Roots.roots());
    Marker->TranslationUnit->Views.assign(Views.begin(), Views.end());
    SummaryBuilder.addSummary(
        SummaryBuilder.addEntity(EntityName(TranslationUnitMarkerUSR, "", {}),
                                 EntityLinkageType::Internal),
        std::move(Marker));
  }

  /// \returns the entity of the file \p Path (FileEntityUSRPrefix), adding
  /// it with its summary the first time.
  EntityId addFileEntity(const std::string &Path) {
    if (auto It = FileEntities.find(Path); It != FileEntities.end())
      return It->second;
    EntityId Id =
        SummaryBuilder.addEntity(EntityName(getFileEntityUSR(Path), "", {}),
                                 EntityLinkageType::External);
    FileEntities.emplace(Path, Id);
    auto File = std::make_unique<UnsafetyScoreEntitySummary>();
    File->FilePath = Path;
    // Another path with the same hash already has the entity.
    if (!SummaryBuilder.addSummary(Id, std::move(File)).second)
      llvm::reportFatalUsageError(llvm::Twine("UnsafetyScore: the files '") +
                                  Path + "' and another have the same hash");
    return Id;
  }

  std::map<std::string, EntityId> FileEntities;
};

} // namespace

static TUSummaryExtractorRegistry::Add<UnsafetyScoreExtractor>
    RegisterExtractor(UnsafetyScoreEntitySummary::Name,
                      "Extract operations that may have undefined behavior");

namespace clang::ssaf {
// NOLINTNEXTLINE(misc-use-internal-linkage)
volatile int UnsafetyScoreExtractorAnchorSource = 0;
} // namespace clang::ssaf
