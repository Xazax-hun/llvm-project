//===- UnsafetyScoreNullability.h -------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Nullability annotations as the score uses them. A pointer declared
// `_Nonnull` (or a parameter declared `__attribute__((nonnull))`, a function
// declared `returns_nonnull`) moves the Null obligation of dereferencing it to
// where a value becomes non-null: passing an argument, initializing, assigning
// or returning a value declared so, or casting to such a type. Clang's own
// nullability machinery (Type::getNullability, which sees through typedefs,
// and Sema's inference of `#pragma clang assume_nonnull`) decides what is
// declared `_Nonnull`.
//
// The rule is local and an estimate: a value whose declaration says it is
// non-null is trusted, whoever declares it (another translation unit may see
// the declaration without `_Nonnull`), and however it got there (a pointer
// read before it is initialized, an alias without `_Nonnull` storing null,
// a function called through a pointer of another type). Only what is
// converted in the code being scored is charged.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORENULLABILITY_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORENULLABILITY_H

#include "clang/AST/Type.h"

namespace clang {
class Expr;
class FunctionDecl;

namespace ssaf {

/// \returns whether \p T is an object pointer type declared `_Nonnull`.
bool isNonNullPointer(QualType T);

/// \returns whether the value of \p E is non-null because its declaration
/// says so: it is of a `_Nonnull` type (a parameter, variable or field, the
/// result of a call, a cast, a pointer read through another pointer), a
/// parameter declared `nonnull`, or the result of a function declared
/// `returns_nonnull`, possibly offset by pointer arithmetic (offsetting a
/// non-null pointer to null would leave its object, which the Bounds
/// obligation of the arithmetic charges). A parameter is trusted only if
/// every other declaration of its function in the translation unit declares
/// it `_Nonnull` (as written) or `nonnull` itself, as does every method it
/// overrides, and, if only `nonnull` (assigning it is not charged), only if
/// the body uses it only by reading its value. What
/// an Objective-C method's parameter holds is not trusted: message sends do
/// not convert their arguments.
bool isDeclaredNonNull(const Expr *E);

/// \returns whether a declaration of \p FD declares its parameter \p Index,
/// an object pointer, non-null: a call must pass non-null.
bool requiresNonNullArgument(const FunctionDecl &FD, unsigned Index);

/// \returns whether \p FD, a declaration of it, or a method it overrides
/// declares that it returns a non-null object pointer (or a reference to
/// one): its returns must.
bool requiresNonNullReturn(const FunctionDecl &FD);

/// \returns whether the attribute `nonnull` of \p FD or of its parameter
/// \p Index declares the parameter non-null.
bool hasNonNullAttribute(const FunctionDecl &FD, unsigned Index);

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORENULLABILITY_H
