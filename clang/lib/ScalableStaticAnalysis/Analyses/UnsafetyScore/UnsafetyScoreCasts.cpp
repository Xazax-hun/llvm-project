//===- UnsafetyScoreCasts.cpp ---------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The casts the type system does not check, and the library functions that
// convert as they do (UnsafetyScoreModel.md, Casts).
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreCasts.h"
#include "UnsafetyScoreLibrary.h"
#include "UnsafetyScoreUtils.h"
#include "clang/AST/ASTContext.h"
#include "clang/AST/DeclCXX.h"
#include "clang/AST/DeclTemplate.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ExprCXX.h"
#include "clang/Basic/Builtins.h"

using namespace clang;
using namespace ssaf;

bool ssaf::removesQualifiers(QualType From, QualType To,
                             const ASTContext &Ctx) {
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

bool ssaf::castsAwayQualifiers(const Expr *Operand, QualType To,
                               const ASTContext &Ctx) {
  QualType From = Operand->getType();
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

bool ssaf::castsAwayQualifiers(const ExplicitCastExpr *CE,
                               const ASTContext &Ctx) {
  return castsAwayQualifiers(CE->getSubExprAsWritten(), CE->getTypeAsWritten(),
                             Ctx);
}

bool ssaf::accessesAnyObject(QualType To, const ASTContext &Ctx) {
  To = Ctx.getCanonicalType(To).getUnqualifiedType();
  return To->isVoidType() || To->isStdByteType() ||
         (To->isCharType() && (!Ctx.getLangOpts().CPlusPlus ||
                               !To->isSpecificBuiltinType(BuiltinType::SChar)));
}

bool ssaf::mayAlias(QualType To, QualType From, const ASTContext &Ctx) {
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

bool ssaf::mayHaveTrapRepresentation(QualType T, const ASTContext &Ctx,
                                     bool Enums, unsigned Depth) {
  T = T.getCanonicalType();
  if (T->isAnyPointerType() || T->isBlockPointerType() ||
      T->isMemberPointerType() || T->isReferenceType() || T->isBooleanType())
    return true;
  if (const auto *ET = T->getAs<EnumType>()) {
    // An enumeration whose underlying type is `bool` has its values only.
    const EnumDecl *ED = ET->getDecl()->getDefinitionOrSelf();
    QualType Underlying = ED->getIntegerType();
    if (!Underlying.isNull() && Underlying->isBooleanType())
      return true;
    return Enums && Ctx.getLangOpts().CPlusPlus && !ED->isFixed();
  }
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
  return anyFieldOrBaseType(*RD, [&](QualType Sub) {
    return mayHaveTrapRepresentation(Sub, Ctx, Enums, Depth + 1);
  });
}

/// \returns the integer or enumeration type whose values are exactly those
/// of \p T, if it has one: \p T itself, or what the structure \p T wraps
/// (isUncheckedPointeeConversion).
static QualType getRepresentation(QualType T, const ASTContext &Ctx,
                                  unsigned Depth = 0) {
  T = Ctx.getCanonicalType(T).getUnqualifiedType();
  if (T->isEnumeralType())
    return mayHaveTrapRepresentation(T, Ctx, /*Enums=*/true) ? QualType() : T;
  if (const auto *BT = T->getAs<BuiltinType>())
    return BT->isInteger() && !BT->isBooleanType() ? T : QualType();
  const RecordDecl *RD = T->getAsRecordDecl();
  if (!RD || RD->isUnion() || Depth > 8 || !(RD = RD->getDefinition()))
    return QualType();
  if (const auto *CRD = dyn_cast<CXXRecordDecl>(RD);
      CRD && (!CRD->isStandardLayout() || !CRD->isTriviallyCopyable() ||
              CRD->getNumBases()))
    return QualType();
  if (RD->field_empty() || std::next(RD->field_begin()) != RD->field_end())
    return QualType();
  const FieldDecl *Field = *RD->field_begin();
  if (Field->isBitField() || Field->getType()->isIncompleteType() ||
      Ctx.getTypeSizeInChars(T) != Ctx.getTypeSizeInChars(Field->getType()))
    return QualType();
  return getRepresentation(Field->getType(), Ctx, Depth + 1);
}

bool ssaf::isUncheckedPointeeConversion(QualType To, QualType From,
                                        const ASTContext &Ctx,
                                        bool RelaxedAliasing) {
  if (mayAlias(To, From, Ctx))
    return false;
  QualType ToValues = getRepresentation(To, Ctx);
  QualType FromValues = getRepresentation(From, Ctx);
  if (ToValues.isNull() || FromValues.isNull() ||
      Ctx.getTypeSizeInChars(To) != Ctx.getTypeSizeInChars(From) ||
      Ctx.getTypeAlignInChars(To) != Ctx.getTypeAlignInChars(From))
    return true;
  if (RelaxedAliasing)
    return false;
  // The member of a structure is accessed as part of the structure: that
  // aliases an object of the type of the member (or a character type), not
  // one of another structure, nor of another type the member's character
  // type could access (`struct { unsigned char c; }` and `char8_t`). A
  // character type reads any object, but an object read through another
  // type is not one (reading a `char` as a `char8_t` is not allowed), or it
  // would launder `E1 *` to `E2 *` through `char *`.
  bool ToRecord = To->isRecordType(), FromRecord = From->isRecordType();
  if (ToRecord && FromRecord)
    return true;
  if (ToRecord || FromRecord) {
    QualType Wrapped = ToRecord ? ToValues : FromValues;
    QualType Other = ToRecord ? FromValues : ToValues;
    if (ToRecord && accessesAnyObject(Other, Ctx) &&
        !Ctx.hasSameUnqualifiedType(Other, Wrapped))
      return true;
    return !mayAlias(Other, Wrapped, Ctx);
  }
  return !mayAlias(ToValues, FromValues, Ctx);
}

bool ssaf::isUncheckedBitCast(QualType To, QualType From, const ASTContext &Ctx,
                              bool RelaxedAliasing) {
  if (Ctx.hasSameUnqualifiedType(To, From))
    return false;
  if (To->isPointerType() && From->isPointerType())
    return removesQualifiers(From, To, Ctx) ||
           isUncheckedPointeeConversion(To->getPointeeType(),
                                        From->getPointeeType(), Ctx,
                                        RelaxedAliasing);
  return mayHaveTrapRepresentation(To, Ctx, /*Enums=*/true);
}

bool ssaf::isUncheckedCastKind(const CastExpr *CE, const ASTContext &Ctx,
                               bool RelaxedAliasing) {
  QualType To = CE->getType();
  QualType From = CE->getSubExpr()->getType();
  switch (CE->getCastKind()) {
  case CK_BitCast:
    // Objective-C object and block pointers are not PointerTypes; messages to
    // them are checked by the runtime.
    if (!To->isPointerType() || !From->isPointerType())
      return false;
    return isUncheckedPointeeConversion(
        To->getPointeeType(), From->getPointeeType(), Ctx, RelaxedAliasing);
  case CK_LValueBitCast:
    // `reinterpret_cast<T &>(x)` views `x` as `*reinterpret_cast<T *>(&x)`.
    return isUncheckedPointeeConversion(To, From, Ctx, RelaxedAliasing);
  case CK_LValueToRValueBitCast:
    // `__builtin_bit_cast` to a type with values that its bits may not be.
    return isUncheckedBitCast(To, From, Ctx, RelaxedAliasing);
  case CK_IntegralToPointer:
  case CK_BaseToDerived:
  case CK_DerivedToBaseMemberPointer:
  case CK_ReinterpretMemberPointer:
    return true;
  default:
    return false;
  }
}

bool ssaf::isDowncast(const CastExpr *CE) {
  const auto *Explicit = dyn_cast<ExplicitCastExpr>(CE);
  const Expr *Operand =
      Explicit ? Explicit->getSubExprAsWritten() : CE->getSubExpr();
  for (const Expr *E = CE; E != Operand;) {
    const auto *Step = dyn_cast<CastExpr>(E);
    if (!Step)
      break;
    if (Step->getCastKind() == CK_BaseToDerived)
      return true;
    E = Step->getSubExpr();
  }
  return false;
}

const Expr *ssaf::withoutByteViews(const Expr *E, const ASTContext &Ctx) {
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

QualType ssaf::getSharedPointerElementType(QualType T, const ASTContext &Ctx) {
  const auto *Spec = dyn_cast_or_null<ClassTemplateSpecializationDecl>(
      T.getNonReferenceType()->getAsCXXRecordDecl());
  if (!Spec || getStdClassName(Spec) != "shared_ptr" ||
      Spec->getTemplateArgs().size() < 1 ||
      Spec->getTemplateArgs()[0].getKind() != TemplateArgument::Type)
    return QualType();
  QualType Element = Spec->getTemplateArgs()[0].getAsType();
  if (const ArrayType *AT = Ctx.getAsArrayType(Element))
    Element = AT->getElementType();
  return Element;
}

std::optional<ByteCopy> ssaf::getByteCopy(const FunctionDecl &FD) {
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

bool ssaf::isByteSet(const FunctionDecl &FD) {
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

QualType ssaf::getTrapDestination(const Expr *Dest, const ASTContext &Ctx) {
  QualType T = withoutByteViews(Dest, Ctx)->getType();
  if (!T->isPointerType())
    return QualType();
  QualType To = Ctx.getBaseElementType(T->getPointeeType());
  if (accessesAnyObject(To, Ctx) ||
      !mayHaveTrapRepresentation(To, Ctx, /*Enums=*/true))
    return QualType();
  return To;
}

const Expr *ssaf::getByteCopyCastSource(const Expr *Dest, const Expr *Source,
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

const Expr *ssaf::getLibraryCastOperand(const CallExpr &Call,
                                        const FunctionDecl &FD, bool System,
                                        const ASTContext &Ctx,
                                        bool RelaxedAliasing) {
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
  if (!FD.isInStdNamespace() || !FD.getIdentifier() || Call.getNumArgs() > 2)
    return nullptr;
  StringRef Name = FD.getName();
  const Expr *Operand = Call.getArg(0);
  // `std::bit_cast` is `__builtin_bit_cast`.
  if (Name == "bit_cast") {
    if (!isUncheckedBitCast(Call.getType(), Operand->getType(), Ctx,
                            RelaxedAliasing))
      return nullptr;
    return Operand;
  }
  // `std::start_lifetime_as<T>(p)` is `reinterpret_cast<T *>(p)`, of the
  // pointer before it is converted to `void *`.
  if (Name == "start_lifetime_as" || Name == "start_lifetime_as_array") {
    const Expr *Pointer = withoutByteViews(Operand, Ctx);
    if (!Call.getType()->isPointerType() ||
        !Pointer->getType()->isPointerType() ||
        !isUncheckedPointeeConversion(Call.getType()->getPointeeType(),
                                      Pointer->getType()->getPointeeType(), Ctx,
                                      RelaxedAliasing))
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
    Unchecked = isUncheckedPointeeConversion(To, From, Ctx, RelaxedAliasing);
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
