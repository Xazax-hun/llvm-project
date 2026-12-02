//===- UnsafetyScoreNonNull.h -----------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Finds the dereferences whose pointer is known to be non-null, so their Null
// obligation is discharged.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORENONNULL_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORENONNULL_H

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"

namespace clang {
class ASTContext;
class Expr;
class FunctionDecl;

namespace ssaf {

/// Maps each dereference charged a Null obligation (`*p`, `p->m`, `p[i]`,
/// `p->*m`) to the pointer it dereferences.
using DereferenceSites = llvm::DenseMap<const Expr *, const Expr *>;

/// \returns the dereferences among \p Sites in the body of \p FD whose
/// pointer is a local variable or parameter that is non-null on every path
/// reaching them: it was compared against null, assigned a non-null value, or
/// dereferenced at an earlier site (where it being null would already have
/// been undefined).
llvm::DenseSet<const Expr *>
findNonNullDereferences(const FunctionDecl &FD, const DereferenceSites &Sites,
                        ASTContext &Ctx);

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORENONNULL_H
