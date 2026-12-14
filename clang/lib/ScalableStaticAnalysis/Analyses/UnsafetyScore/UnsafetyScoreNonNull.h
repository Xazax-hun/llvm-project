//===- UnsafetyScoreNonNull.h -----------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Finds the dereferences whose pointer is known to be non-null, so their Null
// obligation is discharged, and the values (call arguments) that are; and the
// divisions whose divisor is known to be nonzero.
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
class CXXRecordDecl;
class Expr;
class FunctionDecl;
class QualType;

namespace ssaf {
class SmartPointerKnowledge;

/// Maps each dereference charged a Null obligation (`*p`, `p->m`, `p[i]`,
/// `p->*m`, and `*p`, `p->m`, `p[i]`, `p.operator*()` of a standard smart
/// pointer) to the
/// pointer (or smart pointer) it dereferences, and each value charged one for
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
///  - the dereferences among \p Sites whose pointer is non-null on every
///    path reaching them: it was compared against null (`p`, `p != nullptr`,
///    `p.get()` for a smart pointer), assigned a non-null value (`new T`
///    without `std::nothrow`, `std::make_unique<T>()`, `u.reset(new T)`), or
///    dereferenced at an earlier site (where it being null would already
///    have been undefined), and nothing since may have changed it. The
///    pointer is a local variable or parameter, a global or static
///    variable, or a field of one or of `this` (`this->m`, `p->a`, `r.a`);
///    see UnsafetyScoreNonNull.cpp for what may change each;
///  - the expressions among \p Values that are non-null wherever they are
///    evaluated: such a pointer, or a value that is never null, as `&x`,
///    `this`, an array or a function, or a non-placement `new`, or one
///    \p IsDeclaredNonNull accepts (whose type says so). The body is only
///    analyzed if a dereference or value depends on a pointer it tracks.
/// A site that converts a variable to a pointer declared non-null makes it
/// non-null after it, as a dereference does: had it been null, that
/// obligation would have been violated.
/// The smart pointers the extraction configuration \p Pointers says are
/// nullable are followed as the standard ones are, and so are the pointers
/// its guardians are given (`protect(p)->m` is as null as `p`); it records
/// the entries that decide something.
NonNullResults
analyzeNonNull(const FunctionDecl *FD, const DereferenceSites &Sites,
               llvm::ArrayRef<const Expr *> Values, ASTContext &Ctx,
               llvm::function_ref<bool(const Expr *)> IsDeclaredNonNull,
               const SmartPointerKnowledge &Pointers);

/// Analyzes the body of \p FD, which may be null, to find the divisions and
/// remainders among \p Sites (each mapped to its divisor) whose divisor is a
/// local variable or parameter nonzero on every path reaching them: it was
/// compared against zero (`b`, `b != 0`, `b == 0`, `b > 0`, `b < 0`), assigned
/// a nonzero constant or a variable known to be nonzero, or divided by at an
/// earlier site, and nothing since assigned it. Only variables that are only
/// read or assigned are tracked, as for analyzeNonNull.
llvm::DenseSet<const Expr *> analyzeNonZero(const FunctionDecl *FD,
                                            const DereferenceSites &Sites,
                                            ASTContext &Ctx);

/// \returns whether \p T (or \p RD) is a standard smart pointer whose null
/// checks the analysis follows: a `std::shared_ptr`, or a `std::unique_ptr`
/// holding a raw pointer (not one whose deleter names a fancy `pointer` type).
bool isTrackedSmartPointer(QualType T);
bool isTrackedSmartPointer(const CXXRecordDecl *RD);

/// \returns whether \p E designates (part of) a weak declaration, whose
/// address may be null: `w`, `w.m`, `w.a[i]`.
bool refersToWeak(const Expr *E);

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORENONNULL_H
