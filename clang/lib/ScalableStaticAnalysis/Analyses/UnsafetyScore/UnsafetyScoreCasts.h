//===- UnsafetyScoreCasts.h -------------------------------------*- C++ -*-===//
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

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORECASTS_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORECASTS_H

#include "clang/AST/Type.h"

namespace clang {
class ASTContext;
class CallExpr;
class CastExpr;
class ExplicitCastExpr;
class Expr;
class FunctionDecl;

namespace ssaf {

/// \returns whether converting a value of type \p From to type \p To removes
/// a qualifier at any level of indirection, as `const_cast<T *>(cp)` does.
bool removesQualifiers(QualType From, QualType To, const ASTContext &Ctx);

/// \returns whether converting the operand \p Operand of an explicit cast to
/// the type \p To written in the cast removes a qualifier at any level of
/// indirection, as `const_cast<T *>(cp)` does.
bool castsAwayQualifiers(const Expr *Operand, QualType To,
                         const ASTContext &Ctx);

/// \returns whether the explicit cast \p CE removes a qualifier at any level
/// of indirection, as `const_cast<T *>(cp)` does.
bool castsAwayQualifiers(const ExplicitCastExpr *CE, const ASTContext &Ctx);

/// \returns whether a glvalue of type \p To may access an object of any type:
/// \p To is `void`, `char`, `unsigned char` or `std::byte` (in C, any
/// character type).
bool accessesAnyObject(QualType To, const ASTContext &Ctx);

/// \returns whether accessing an object of type \p From through a glvalue of
/// type \p To is allowed by the aliasing rules: through `char`, `unsigned
/// char` and `std::byte` (in C, any character type), or as the signed or
/// unsigned variant of its type.
bool mayAlias(QualType To, QualType From, const ASTContext &Ctx);

/// \returns whether viewing an object of type \p From as one of type \p To,
/// as a pointer cast does, is unchecked: unless the aliasing rules allow it
/// (mayAlias), or both have the same representation. They do if each is an
/// integer type other than `bool` (character types included), an
/// enumeration whose every value is one of its underlying type
/// (mayHaveTrapRepresentation), or a trivially copyable, standard-layout
/// structure with no base and nothing but one such member (`struct { uint8_t
/// value; }`), and both have the same size and alignment, so that every bit
/// pattern of one is a value of the other. Under the aliasing rules, that
/// view is still undefined unless one of the integer types is `char`,
/// `unsigned char` or `std::byte`, or the signed or unsigned variant of the
/// other (`char16_t` and `uint16_t` are distinct). A structure is accessed as
/// itself (struct-path TBAA): never as another structure, and through a
/// character member, only as a character type, not as `char8_t` or an
/// enumeration. \p RelaxedAliasing is whether the translation unit drops
/// those rules (-fno-strict-aliasing).
bool isUncheckedPointeeConversion(QualType To, QualType From,
                                  const ASTContext &Ctx, bool RelaxedAliasing);

/// \returns whether reinterpreting the bits of a value of type \p From as
/// type \p To (`__builtin_bit_cast`, `std::bit_cast`) is unchecked: never to
/// the same type; from a pointer to another, as a pointer cast
/// (isUncheckedPointeeConversion) or if it removes a qualifier; otherwise,
/// if \p To has values its bits may not be (mayHaveTrapRepresentation).
bool isUncheckedBitCast(QualType To, QualType From, const ASTContext &Ctx,
                        bool RelaxedAliasing);

/// \returns whether reading an object of type \p T may read a trap
/// representation if its bytes are those of another type: a pointer (to an
/// object, a function or a member, or a block), a reference (a field of
/// one), a `bool` (or an enumeration whose underlying type it is), an object
/// of a dynamic class (its virtual table pointer), or an aggregate holding
/// one;
/// with \p Enums, in C++, an enumeration without a fixed underlying type
/// too, whose values are limited to the bits its enumerators need (one with
/// a fixed type, and any C enumeration, has every value of that type).
bool mayHaveTrapRepresentation(QualType T, const ASTContext &Ctx, bool Enums,
                               unsigned Depth = 0);

/// \returns whether a step of a cast reinterprets the bits of its operand or
/// converts to a derived class without a check (for a member pointer, to a
/// member of a base: `static_cast<int Base::*>(&Derived::m)`).
/// \p RelaxedAliasing is as isUncheckedPointeeConversion's.
bool isUncheckedCastKind(const CastExpr *CE, const ASTContext &Ctx,
                         bool RelaxedAliasing);

/// \returns whether \p CE converts to a derived class, as
/// `static_cast<Derived &>(*this)` does in a CRTP base. Whether what it
/// converts is `this` itself is decided by its origin (exportObligations).
bool isDowncast(const CastExpr *CE);

/// \returns \p E without the conversions that only view the object it
/// points to as bytes: to `void *`, `char *`, `unsigned char *` or
/// `std::byte *` (accessesAnyObject), implicit or explicit, and those that
/// only add qualifiers.
const Expr *withoutByteViews(const Expr *E, const ASTContext &Ctx);

/// \returns the type of the elements of the standard `shared_ptr` type \p T
/// (of an array, its elements), if \p T is one.
QualType getSharedPointerElementType(QualType T, const ASTContext &Ctx);

/// Where a builtin copies bytes: the index of the argument pointing to where
/// it copies, and of the one pointing to what it copies.
struct ByteCopy {
  unsigned Dest;
  unsigned Source;
};

/// \returns where \p FD copies bytes, if it is `memcpy`, `memmove`,
/// `mempcpy`, `memccpy`, `bcopy` or a builtin they may be (which may be
/// declared implicitly, nowhere: not in a system header).
std::optional<ByteCopy> getByteCopy(const FunctionDecl &FD);

/// \returns whether \p FD sets bytes to a value, as `memset` does (`bzero`
/// only sets them to zero).
bool isByteSet(const FunctionDecl &FD);

/// \returns the type of the objects the pointer \p Dest points to before it
/// is viewed as bytes (of an array, its elements), if bytes written there
/// may make a trap representation (mayHaveTrapRepresentation).
QualType getTrapDestination(const Expr *Dest, const ASTContext &Ctx);

/// \returns the source of copying the bytes \p Source points to into the
/// objects \p Dest points to, if that is a bit cast: those objects may have a
/// trap representation, and the source points to another type (bytes of no
/// known type are another type).
const Expr *getByteCopyCastSource(const Expr *Dest, const Expr *Source,
                                  const ASTContext &Ctx);

/// \returns the operand whose value the call \p Call of \p FD converts (a
/// pointer, or what a `shared_ptr` holds), if \p FD is a library function
/// that converts as a cast isUncheckedCastKind charges would, and does so
/// with the types of \p Call (UnsafetyScoreModel.md, Casts in the library).
/// \p System is whether \p FD is system code: the standard functions are
/// only recognized there (elsewhere, their bodies are scored).
/// \p RelaxedAliasing is as isUncheckedPointeeConversion's.
const Expr *getLibraryCastOperand(const CallExpr &Call, const FunctionDecl &FD,
                                  bool System, const ASTContext &Ctx,
                                  bool RelaxedAliasing);

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORECASTS_H
