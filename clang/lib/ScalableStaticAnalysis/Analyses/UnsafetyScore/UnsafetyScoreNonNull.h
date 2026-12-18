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
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"

namespace clang {
class ASTContext;
class CXXRecordDecl;
class Decl;
class Expr;
class FunctionDecl;
class QualType;
class VarDecl;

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

/// \returns whether \p T (or \p RD) is a standard smart pointer whose null
/// checks the analysis follows: a `std::shared_ptr`, or a `std::unique_ptr`
/// holding a raw pointer (not one whose deleter names a fancy `pointer` type).
bool isTrackedSmartPointer(QualType T);
bool isTrackedSmartPointer(const CXXRecordDecl *RD);

/// What a scan of a function or block (the lambdas and blocks in it
/// included) finds of its automatic variables that are object pointers, or
/// smart pointers whose null checks are followed (isTrackedSmartPointer, or
/// nullable ones of \p Pointers), none of them volatile.
struct LocalVariableUses {
  struct Uses {
    /// Every use reads it, or is the left-hand side of an assignment whose
    /// result is only read or discarded (noteUnaliasedResults), or captures
    /// it by reference in a lambda; for a smart pointer, observes or assigns
    /// it. Anything else (taking its address, binding a reference to it,
    /// incrementing it, calling `reset`) may make it hold something else.
    bool OnlyAssigned = true;
    /// Further, no lambda or block assigns it, nor captures it explicitly
    /// by reference: nothing may change it behind the function's back.
    bool Trackable = true;
    /// The values the assignments of a pointer give it.
    llvm::SmallVector<const Expr *, 1> Values;
  };
  llvm::MapVector<const VarDecl *, Uses> Variables;
};

/// Scans \p D (a function or block, which a contributor may own). \p All:
/// in template instantiations and implicit code too.
LocalVariableUses findLocalVariableUses(const Decl &D,
                                        const SmartPointerKnowledge &Pointers,
                                        bool All = false);

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORENONNULL_H
