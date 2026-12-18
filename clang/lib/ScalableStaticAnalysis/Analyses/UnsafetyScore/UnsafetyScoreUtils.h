//===- UnsafetyScoreUtils.h -------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Small helpers the parts of the unsafety score share: looking through
// expression wrappers, classifying types, and saturating counts.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREUTILS_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREUTILS_H

#include "clang/AST/Expr.h"
#include "clang/AST/Type.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"
#include <cstdint>
#include <functional>
#include <memory>

namespace clang {
class CXXMethodDecl;
class CXXRecordDecl;
class ClassTemplateSpecializationDecl;
class Expr;
class RecordDecl;
class VarDecl;

namespace ssaf {

/// \returns \p E without its parentheses and full-expression wrappers.
const Expr *ignoreParensAndFullExprs(const Expr *E);

/// \returns \p E without parentheses and qualification conversions.
const Expr *ignoreParenNoOpCasts(const Expr *E);

/// \returns \p E without parentheses, full-expression wrappers, the
/// materialization and binding of temporaries, and the implicit conversions
/// that keep the object (qualification and constructor conversions).
const Expr *ignoreTemporaries(const Expr *E);

/// A step of ignoreTemporaries, for IgnoreExprNodes: one wrapper but
/// parentheses.
Expr *ignoreTemporarySingleStep(Expr *E);

/// As ignoreTemporarySingleStep, or a copy, which holds what the original
/// does: a user-defined conversion, a copy or move construction.
Expr *ignoreCopySingleStep(Expr *E);

/// \returns \p E without parentheses and the implicit conversions that keep
/// the object it designates (qualification and derived-to-base ones) and,
/// if \p SamePointer, the pointer it is (loads and bit casts).
const Expr *ignoreSameObjectCasts(const Expr *E, bool SamePointer = false);

/// \returns whether a value of type \p T is a pointer to an object (also an
/// Objective-C object pointer), or a reference to one.
bool isPointerLike(QualType T);

/// \returns whether \p T is a pointer to an object: a C or C++ one
/// (Type::isObjectPointerType) or an Objective-C object pointer, which code
/// without ARC manages by hand as a raw pointer.
bool isDataPointerType(QualType T);

/// \returns the declaration whose storage \p E designates (a part of: a
/// member, an element of an array), reached without a pointer or reference.
const ValueDecl *getRootDecl(const Expr *E);

/// \returns the variable getRootDecl gives, if it is one.
inline const VarDecl *getRootVariable(const Expr *E) {
  return dyn_cast_or_null<VarDecl>(getRootDecl(E));
}

/// \returns whether \p E designates (part of) a weak declaration, whose
/// address may be null: `w`, `w.m`, `w.a[i]`.
inline bool refersToWeak(const Expr *E) {
  const ValueDecl *D = getRootDecl(E);
  return D && D->isWeak();
}

/// \returns the object the member function call \p Call calls it on: the
/// implicit object argument, or the first argument of an operator call.
const Expr *getObjectArgument(const CallExpr *Call);

/// \returns whether \p Pred holds for a method \p MD overrides, directly or
/// not.
bool anyOverridden(const CXXMethodDecl *MD,
                   llvm::function_ref<bool(const CXXMethodDecl *)> Pred);

/// \returns the name of the standard library class \p RD, or an empty string
/// if it is not one.
llvm::StringRef getStdClassName(const CXXRecordDecl *RD);

/// \returns whether \p RD is a standard smart pointer: `std::unique_ptr`,
/// `std::shared_ptr` or `std::weak_ptr`.
bool isStdSmartPointer(const CXXRecordDecl *RD);

/// \returns whether \p Pred holds for the type of a field of the record
/// definition \p RD or, failing that, of one of its bases.
bool anyFieldOrBaseType(const RecordDecl &RD,
                        llvm::function_ref<bool(QualType)> Pred);

/// Traverses with \p V the semantic form of the braced list \p E (\p E if it
/// has none, in a template), rather than its syntactic form, as a visitor
/// that does not visit implicit code would: only there are the conversions
/// and constructions of its elements, and the functions an element naming
/// an overload set names. An element initializing a range of them
/// (`[0 ... 9] = E`) is traversed once.
template <typename Visitor>
bool traverseSemanticForm(Visitor &V, const InitListExpr *E) {
  if (const InitListExpr *Semantic = E->getSemanticForm())
    E = Semantic;
  if (!V.WalkUpFromInitListExpr(E))
    return false;
  llvm::SmallPtrSet<const Stmt *, 8> Seen;
  return llvm::all_of(E->children(), [&](const Stmt *S) {
    return !Seen.insert(S).second || V.TraverseStmt(S);
  });
}

/// \returns whether an object of class \p RD owns what it points to, which
/// lives as long as it does: an owner (`[[gsl::Owner]]`, as the standard
/// containers and strings are), or a standard smart pointer.
bool ownsWhatItPointsTo(const CXXRecordDecl *RD);

/// Calls \p Fn on each type template argument of \p Spec, those of packs
/// among them.
void forEachTypeArgument(const ClassTemplateSpecializationDecl *Spec,
                         llvm::function_ref<void(QualType)> Fn);

/// Tells whether a value of a type holds pointers, so that storing it where
/// it outlives the function is an escape, and passing it to a callee that is
/// not known is charged (UnsafetyScoreModel.md, Escapes): it is a
/// pointer to an object (`void *` among them, and an Objective-C object
/// pointer but under ARC, which retains what is stored, unless it is
/// `__unsafe_unretained`), a reference or a block pointer, or an array, class
/// or union one of whose elements, fields or bases does; a view (a gsl::Pointer
/// type) and a type-erased callable
/// (`std::function`) do, an owner (a container, a string, a smart pointer)
/// if one of its type arguments does (what it points to itself lives as long
/// as it does), or if it is not a template (`std::any`), and so does an
/// incomplete class. Shared by the contributors of a translation unit, which
/// also ask it what lets a pointer escape where it is stored (holdsEscaping).
class PointerHolders {
public:
  /// Which Objective-C object pointers hold one.
  enum class Objects { All, Unretained, None };

  /// \p ARC if the translation unit uses automatic reference counting.
  explicit PointerHolders(bool ARC = false)
      : Counted(ARC ? Objects::Unretained : Objects::All) {}

  bool holds(QualType T);

  /// \returns whether a value of type \p T holds pointers other than
  /// Objective-C object pointers (which have no Bounds).
  bool holdsBesidesObjects(QualType T);

  /// How a class is trusted to own what it points to, as far as storing an
  /// object of it lets pointers escape.
  enum class Ownership {
    /// Not trusted: as holds says.
    None,
    /// What its pointer fields point to (an owner class of the extraction
    /// configuration): only its other fields and bases may hold pointers.
    Pointees,
    /// As Pointees, but the values of its type arguments are its elements,
    /// which may hold pointers (an annotated owner class template, which
    /// may be a container).
    PointeesAndElements,
    /// What it points to (a `std::unique_ptr` or `std::shared_ptr`): only
    /// its type arguments after the first (a deleter) may hold pointers.
    SmartPointer,
  };

  /// Sets what \p Classify says of each class for holdsEscaping.
  void setOwnership(std::function<Ownership(const CXXRecordDecl *)> Classify);

  /// \returns whether storing a value of type \p T where it outlives the
  /// function lets a pointer escape: as holds, but what an owner class
  /// (setOwnership) owns does not, as the owner keeps it alive itself
  /// (UnsafetyScoreModel.md, Escapes).
  bool holdsEscaping(QualType T);

  /// \returns the outermost owner class (setOwnership) found in a value of
  /// type \p T holding pointers, looking where holds does (its fields and
  /// bases, the type arguments of a standard owner): the class trusted when
  /// storing the value lets no pointer escape though it holds some.
  const CXXRecordDecl *findOwner(QualType T);

private:
  explicit PointerHolders(Objects Counted) : Counted(Counted) {}

  bool holds(const RecordDecl *RD);
  const CXXRecordDecl *
  findOwner(QualType T, llvm::SmallPtrSetImpl<const RecordDecl *> &Seen);

  Objects Counted;
  std::function<Ownership(const CXXRecordDecl *)> Classify;
  std::unique_ptr<PointerHolders> WithoutObjects;
  std::unique_ptr<PointerHolders> Escaping;
  unsigned Cycles = 0;
  llvm::DenseMap<const RecordDecl *, bool> Memo;
  llvm::SmallPtrSet<const RecordDecl *, 8> Visiting;
};

/// Adds \p N to \p Into, saturating.
inline void addTo(uint64_t &Into, uint64_t N) {
  Into = llvm::SaturatingAdd(Into, N);
}

/// Millipoints, printed as points with three decimals.
struct Points {
  uint64_t Millipoints;
  friend llvm::raw_ostream &operator<<(llvm::raw_ostream &OS, Points P) {
    return OS << P.Millipoints / 1000 << "."
              << llvm::format("%03u", unsigned(P.Millipoints % 1000));
  }
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREUTILS_H
