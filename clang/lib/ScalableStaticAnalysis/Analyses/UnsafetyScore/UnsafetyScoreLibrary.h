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

#include "UnsafetyScoreSystem.h"
#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"

namespace clang {
class ASTContext;
class CallExpr;
class CXXRecordDecl;
class Expr;
class QualType;
class FunctionDecl;
class Stmt;

namespace ssaf {

/// The precondition of a call to, or construction by, a standard library
/// operation.
struct LibraryPrecondition {
  ObligationCategory Category;
  /// The function implementing the operation.
  const FunctionDecl *Callee;
  /// Whether the library may check the precondition itself. Constructing a
  /// view from a pointer, for one, cannot be checked; nor can indexing a
  /// `std::unique_ptr<T[]>`, which only knows the extent of arrays with a
  /// cookie (libc++ checks nothing for trivially destructible elements).
  bool Checkable;
};

/// \returns the preconditions of \p E if it calls or constructs with a
/// standard library operation that has some, e.g. `std::vector::operator[]`,
/// or an iterator's `operator*`.
llvm::SmallVector<LibraryPrecondition, 2> getLibraryPrecondition(const Expr *E);

/// \returns the object of \p Call if it accesses an element through it, a
/// view (a class annotated `[[gsl::Pointer]]`, as clang infers for
/// `std::span`, `std::basic_string_view` and the iterators of the standard
/// containers): its `operator*`, `operator[]`, its `operator->` if the
/// library charges its precondition (otherwise the member access
/// dereferences the pointer it returns, see getLibraryPrecondition), or the
/// `front`, `back` or `at` of `std::span` and `std::basic_string_view`. The
/// object is a pointer to the view for `p->front()`.
const Expr *getAccessedView(const CallExpr *Call);

/// \returns whether a value of type \p T is a view: a class annotated
/// `[[gsl::Pointer]]` (as clang infers for `std::span`,
/// `std::basic_string_view` and the iterators of the standard containers),
/// not a reference to one. A view refers to elements it does not own, as a
/// pointer does: accessing them is dereferencing the pointer it holds, and
/// the lifetime safety analysis gives it the borrows of what it views.
bool isViewType(QualType T);

/// \returns whether a view of type \p T (a class annotated `[[gsl::Pointer]]`)
/// only views elements it cannot change: a `std::basic_string_view`, or a
/// `std::span` of const elements. Like a pointer to const, it cannot end
/// what it views.
bool viewsConstElements(QualType T);

/// \returns the name of the standard library class \p RD, or an empty string
/// if it is not one.
llvm::StringRef getStdClassName(const CXXRecordDecl *RD);

/// Tells whether standard library functions check their preconditions and
/// stop the program when they fail, by looking at their bodies, which reflect
/// how the library was configured (e.g. libc++ hardening, libstdc++
/// assertions) where its headers were included.
class LibraryChecks {
public:
  LibraryChecks(const ASTContext &Ctx, const SystemRoots &Roots)
      : Ctx(Ctx), Roots(Roots) {}

  /// \returns whether the body of \p Callee, a function of the standard
  /// library in system code (UnsafetyScoreSystem.h), calls a function that
  /// does not return when
  /// a condition that is not limited to constant evaluation fails, outside
  /// discarded `if constexpr` branches. The library is trusted to check the
  /// right condition. An operation of an iterator adaptor
  /// (`std::reverse_iterator`, `std::move_iterator`) does if it only uses
  /// operations of the iterator it adapts that do.
  bool stopsOnViolation(const FunctionDecl *Callee);

private:
  /// \returns whether \p S uses iterators only through calls of the
  /// operations of library iterators that stop on violation, which it counts
  /// in \p Calls: no other call, nor pointer arithmetic or dereference.
  bool onlyCheckedIteratorOperations(const Stmt *S, unsigned &Calls);

  const ASTContext &Ctx;
  const SystemRoots &Roots;
  llvm::DenseMap<const FunctionDecl *, bool> Cache;
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORELIBRARY_H
