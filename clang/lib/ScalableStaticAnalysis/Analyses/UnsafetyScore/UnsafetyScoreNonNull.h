//===- UnsafetyScoreNonNull.h -----------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Finds the dereferences whose pointer is known to be non-null, so their Null
// obligation is discharged, and the values (call arguments) that are.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORENONNULL_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORENONNULL_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLFunctionalExtras.h"

namespace clang {
class ASTContext;
class Expr;
class FunctionDecl;

namespace ssaf {

/// Maps each dereference charged a Null obligation (`*p`, `p->m`, `p[i]`,
/// `p->*m`) to the pointer it dereferences, and each value charged one for
/// being converted to a pointer declared non-null to itself.
using DereferenceSites = llvm::DenseMap<const Expr *, const Expr *>;

struct NonNullResults {
  /// The dereferences whose pointer is known to be non-null.
  llvm::DenseSet<const Expr *> Dereferences;
  /// The values that are known to be non-null.
  llvm::DenseSet<const Expr *> Values;
};

/// Analyzes the body of \p FD, which may be null for code that is not in a
/// function (e.g. the initializer of a global variable), to find:
///  - the dereferences among \p Sites whose pointer is a local variable or
///    parameter that is non-null on every path reaching them: it was
///    compared against null, assigned a non-null value, or dereferenced at an
///    earlier site (where it being null would already have been undefined);
///  - the expressions among \p Values that are non-null wherever they are
///    evaluated: such a variable, or a value that is never null, as `&x`,
///    `this`, an array or a function, or a non-placement `new`, or one
///    \p IsDeclaredNonNull accepts (whose type says so). The body is only
///    analyzed if a dereference or value depends on a variable it tracks.
/// A site that converts a variable to a pointer declared non-null makes it
/// non-null after it, as a dereference does: had it been null, that
/// obligation would have been violated.
NonNullResults
analyzeNonNull(const FunctionDecl *FD, const DereferenceSites &Sites,
               llvm::ArrayRef<const Expr *> Values, ASTContext &Ctx,
               llvm::function_ref<bool(const Expr *)> IsDeclaredNonNull);

/// \returns whether \p E designates (part of) a weak declaration, whose
/// address may be null: `w`, `w.m`, `w.a[i]`.
bool refersToWeak(const Expr *E);

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORENONNULL_H
