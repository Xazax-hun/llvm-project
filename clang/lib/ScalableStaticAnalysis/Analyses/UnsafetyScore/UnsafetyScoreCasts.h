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

/// \returns whether converting the operand \p Operand of an explicit cast to
/// the type \p To written in the cast removes a qualifier at any level of
/// indirection, as `const_cast<T *>(cp)` does.
bool castsAwayQualifiers(const Expr *Operand, QualType To,
                         const ASTContext &Ctx);

/// \returns whether the explicit cast \p CE removes a qualifier at any level
/// of indirection, as `const_cast<T *>(cp)` does.
bool castsAwayQualifiers(const ExplicitCastExpr *CE, const ASTContext &Ctx);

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
/// \p RelaxedAliasing is whether the translation unit drops the aliasing
/// rules (-fno-strict-aliasing).
bool isUncheckedCastKind(const CastExpr *CE, const ASTContext &Ctx,
                         bool RelaxedAliasing);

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

/// \returns the operand whose value the call \p Call of \p FD converts (a
/// pointer, or what a `shared_ptr` holds), if \p FD is a library function
/// that converts as a cast isUncheckedCastKind charges would, and does so
/// with the types of \p Call (UnsafetyScoreModel.md, Casts in the library).
/// \p System is whether \p FD is system code: the standard functions are
/// only recognized there (elsewhere, their bodies are scored).
/// \p RelaxedAliasing is whether the translation unit drops the aliasing
/// rules (-fno-strict-aliasing).
const Expr *getLibraryCastOperand(const CallExpr &Call, const FunctionDecl &FD,
                                  bool System, const ASTContext &Ctx,
                                  bool RelaxedAliasing);

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORECASTS_H
