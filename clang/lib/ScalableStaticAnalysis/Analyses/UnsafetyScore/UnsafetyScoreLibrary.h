//===- UnsafetyScoreLibrary.h -----------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The preconditions of standard library operations whose violation is
// undefined behavior, and whether the implementation in use checks them.
//
// The operations are an interim, hard-coded list; a reviewed list of trusted
// abstractions is to replace it.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORELIBRARY_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORELIBRARY_H

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "llvm/ADT/DenseMap.h"
#include <optional>

namespace clang {
class ASTContext;
class Expr;
class FunctionDecl;

namespace ssaf {

/// The precondition of a call to, or construction by, a standard library
/// operation.
struct LibraryPrecondition {
  ObligationCategory Category;
  /// The function implementing the operation.
  const FunctionDecl *Callee;
  /// Whether the library may check the precondition itself. Constructing a
  /// view from a pointer, for one, cannot be checked.
  bool Checkable;
};

/// \returns the precondition of \p E if it calls or constructs with a
/// standard library operation that has one, e.g. `std::vector::operator[]`.
std::optional<LibraryPrecondition> getLibraryPrecondition(const Expr *E);

/// Tells whether standard library functions check their preconditions and
/// stop the program when they fail, by looking at their bodies, which reflect
/// how the library was configured (e.g. libc++ hardening, libstdc++
/// assertions) where its headers were included.
class LibraryChecks {
public:
  explicit LibraryChecks(const ASTContext &Ctx) : Ctx(Ctx) {}

  /// \returns whether the body of \p Callee, a function of the standard
  /// library in a system header, calls a function that does not return when
  /// a condition that is not limited to constant evaluation fails. The
  /// library is trusted to check the right condition.
  bool stopsOnViolation(const FunctionDecl *Callee);

private:
  const ASTContext &Ctx;
  llvm::DenseMap<const FunctionDecl *, bool> Cache;
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORELIBRARY_H
