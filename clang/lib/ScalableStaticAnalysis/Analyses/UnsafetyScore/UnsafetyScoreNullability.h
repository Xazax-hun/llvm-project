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
// A value is only trusted to be non-null if every way it can get there is
// charged, so:
//  - a parameter is trusted only if every declaration of its function (and
//    every method it overrides) declares it non-null, the function is neither
//    `main` nor an Objective-C method, and, for the attribute (which does
//    not make the parameter's type non-null), the body only reads it; a
//    function whose address escapes is charged where it escapes, for each
//    parameter it trusts or declares `_Nonnull` below the top level (`main`
//    escapes to the runtime); what is read through a parameter of an
//    Objective-C method is not trusted;
//  - a value read through a member or returned by a function of system code
//    (UnsafetyScoreSystem.h) whose type only became `_Nonnull` by
//    instantiating a template
//    (`std::vector<int *_Nonnull>::operator[]`) is not: the library may store
//    null without a conversion the score sees;
//  - an object holding a `_Nonnull` pointer that is zero- or
//    default-initialized, and a conversion that lets one pointer write null
//    where another trusts non-null (`int *_Nonnull *` to `int **` or to
//    `void *`, binding `int *&` to an `int *_Nonnull`), are charged a Null
//    obligation that nothing discharges;
//  - a value read before it is initialized is not trusted: a local variable
//    that clang's uninitialized-values analysis says may be uninitialized
//    where it is read (including `int *_Nonnull p = p;`), a field read in a
//    constructor initializer (or a default member initializer) before the
//    field is initialized;
//  - pointer arithmetic keeps a pointer non-null: offsetting a non-null
//    pointer to null would leave its object, which the Bounds obligation of
//    the arithmetic charges.
//
// Another translation unit may see a declaration with external linkage
// differently (without `_Nonnull` at some level, a function without
// prototype) and give it null without charging a conversion: a parameter of
// a function it calls, the return of a function it defines, a variable or
// field it writes, or what one of them points to. What relies on such a
// declaration says so (Assumptions): a value read from it, and a value read
// through a pointer whose `_Nonnull` level comes from it (`**pp` relies on
// `pp`). Each translation unit records how it sees the declarations it uses
// (viewOf), and the whole-program step charges what relies on a declaration
// translation units see differently (see NullabilityView in
// UnsafetyScore.h). Declarations of system headers are taken to be the same
// everywhere. Static initialization order is not modeled: a dynamically
// initialized `_Nonnull` global read by the initializer of another one in
// another translation unit may still be null.
//
// Known over-charge: a sanitizer that checks the dereferences of a parameter
// declared non-null in its callee (-fsanitize=null) does not discharge the
// conversion at the call, as it would the same dereference written inline;
// the summaries do not say what the callee checks.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORENULLABILITY_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORENULLABILITY_H

#include "clang/AST/Type.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/SmallVector.h"
#include <string>

namespace clang {
class ASTContext;
class CXXRecordDecl;
class Decl;
class Expr;
class FunctionDecl;
class NamedDecl;
class ParmVarDecl;
class SourceManager;

namespace ssaf {

class SystemRoots;

class NullabilityModel {
public:
  /// What is in a system header is what \p Roots says is system code.
  NullabilityModel(ASTContext &Ctx, const SystemRoots &Roots);

  /// The declarations with external linkage whose `_Nonnull` a value being
  /// non-null relies on, which another translation unit may see otherwise:
  /// a ParmVarDecl (its parameter), a FunctionDecl (its return), a VarDecl or
  /// a FieldDecl, at the top level or, for a value read through a pointer,
  /// below.
  using Assumptions = llvm::SmallVector<const NamedDecl *, 2>;

  /// How far a declaration is seen.
  enum class Reach {
    /// Only by its translation unit, or the same way everywhere (it is in a
    /// system header): nothing relying on it needs saying so.
    Local,
    /// By other translation units, as the entity it is.
    External,
    /// By other translation units, but not as an entity that has the same
    /// name in all of them (a field of an anonymous struct): it is not
    /// trusted.
    Untraceable,
  };

  /// \returns whether \p T is an object pointer type declared `_Nonnull`.
  static bool isNonNullPointer(QualType T);

  /// \returns whether the value of \p E is non-null because the declaration
  /// it comes from says so, and every way a value gets there is charged: a
  /// trusted parameter, a variable or field of `_Nonnull` type, the result of
  /// a function declared to return non-null, an explicit cast to a
  /// `_Nonnull` type, or a `_Nonnull` pointer read through another pointer
  /// (relying on the declaration that pointer comes from), or offset by
  /// pointer arithmetic. The declarations it relies on that
  /// other translation units see are added to \p Assumes; without it, only
  /// what relies on none of them is non-null.
  bool isDeclaredNonNull(const Expr *E, Assumptions *Assumes = nullptr);

  /// \returns whether a declaration of \p FD declares its parameter \p Index,
  /// an object pointer, non-null: a call must pass non-null.
  bool requiresNonNullArgument(const FunctionDecl &FD, unsigned Index) const;

  /// \returns whether \p FD, a declaration of it, or a method it overrides
  /// declares that it returns a non-null object pointer (or a reference to
  /// one): its returns must.
  bool requiresNonNullReturn(const FunctionDecl &FD) const;

  /// \returns whether the body of the function of \p P may rely on \p P
  /// being non-null, which its calls are charged for.
  bool trustsParam(const ParmVarDecl *P);

  /// Likewise, adding to \p Assumes the declarations of \p P (in the method
  /// it overrides) that other translation units see.
  bool trustsParam(const ParmVarDecl *P, Assumptions &Assumes);

  /// \returns how far \p D, a parameter, a function (for its return), a
  /// variable or a field, is seen.
  Reach reachOf(const NamedDecl *D) const;

  /// \returns the shape of how this translation unit sees \p D, a function,
  /// a variable or a field (see NullabilityView in UnsafetyScore.h), or an
  /// empty string if it has no pointer to record.
  std::string viewOf(const NamedDecl *D) const;

  /// \returns whether \p T, a pointer, reference or array, declares
  /// `_Nonnull` a pointer it points to or holds (at any level below): what
  /// is read through a value of type \p T may be trusted, so whatever gives
  /// such a value unseen (calls through an escaped function, the runtime
  /// calling `main`) is charged.
  bool nonNullBelow(QualType T) const;

  /// \returns whether the attribute `nonnull` of \p FD or of its parameter
  /// \p Index declares the parameter non-null.
  static bool hasNonNullAttribute(const FunctionDecl &FD, unsigned Index);

  /// \returns \p FD and the methods it overrides, directly or not.
  static llvm::SmallVector<const FunctionDecl *, 2>
  withOverridden(const FunctionDecl &FD);

  /// Prepares for the contributor \p D: finds the values its code reads
  /// before they are initialized (see the file comment), which are not
  /// trusted.
  void enterContributor(const Decl *D);

  /// \returns whether storing \p Source where a value of type \p Target is
  /// expected (a reference binding views the object \p Source designates)
  /// lets one of two aliases store null where the other trusts non-null:
  /// whether, below the outer pointer, the two disagree about which pointers
  /// are `_Nonnull`.
  bool aliasMismatch(const Expr *Source, QualType Target);

  /// \returns whether an object of type \p T holds a `_Nonnull` pointer, in
  /// itself, its array elements, or the fields and bases of the classes it
  /// holds, not through pointers.
  bool holdsNonNull(QualType T);

  /// \returns whether constructing \p RD with its implicit or defaulted
  /// default constructor leaves a `_Nonnull` pointer it holds null (when
  /// zero-initialized) or indeterminate: one without a default member
  /// initializer, in itself or in a member or base constructed the same way.
  bool defaultConstructionLeavesNull(const CXXRecordDecl *RD);

  /// \returns whether the pointer nullability model of the dataflow framework
  /// (which takes any expression of `_Nonnull` type to be non-null, and the
  /// address of anything as non-null) agrees with this model in \p FD: no
  /// expression in it is of `_Nonnull` type without \p IsDeclaredNonNull
  /// accepting it, and it takes no address that may be null: of a weak
  /// declaration, or, in C, `&*p` or `&p[i]`.
  bool
  agreesWithFlowModel(const FunctionDecl &FD,
                      llvm::function_ref<bool(const Expr *)> IsDeclaredNonNull);

private:
  /// \returns whether the declaration \p FD declares its parameter \p Index
  /// non-null, by its type or an attribute.
  static bool declaresNonNull(const FunctionDecl &FD, unsigned Index);
  bool shapeEquals(QualType A, QualType B, unsigned Depth);
  /// \returns whether \p T has a `_Nonnull` pointer at some level (through
  /// pointers, in what it holds, or in the parameters and result of a
  /// function type).
  bool mentionsNonNull(QualType T, unsigned Depth);
  /// \returns whether \p E, a member access or call, gets a type that is
  /// only `_Nonnull` by instantiating a template of a system header.
  bool nonNullByInstantiation(const Expr *E) const;
  /// Adds \p D to \p Assumes if other translation units see it. \returns
  /// false if they do but not as an entity, so it cannot be relied on.
  bool assume(const NamedDecl *D, Assumptions &Assumes) const;
  /// Adds to \p Assumes the declarations the pointer \p E comes from (the
  /// variable, function or field it is read from, through pointers,
  /// offsets, conditionals and the like), whose types say what \p E points
  /// to. \returns false as assume does.
  bool assumeRoots(const Expr *E, Assumptions &Assumes) const;

  ASTContext &Ctx;
  const SystemRoots &Roots;
  llvm::DenseMap<const ParmVarDecl *, bool> TrustedParams;
  llvm::DenseMap<const RecordDecl *, bool> HoldsNonNull;
  llvm::DenseMap<const CXXRecordDecl *, bool> LeavesNull;
  /// The reads of the current contributor that may read a value before it
  /// is initialized.
  llvm::DenseSet<const Expr *> UninitializedReads;
};

/// \returns \p E without its parentheses and full-expression wrappers.
const Expr *ignoreParensAndFullExprs(const Expr *E);

/// \returns the expressions among \p Values (pointers converted to pointers
/// declared non-null in \p FD) that the pointer nullability model of the
/// dataflow framework (PointerNullabilityAnalysis) proves non-null wherever
/// \p FD evaluates them. The model neither compares nor widens values at loop
/// heads, so only functions whose CFG has no cycle are analyzed, and only
/// those in which it agrees with \p Model given \p IsDeclaredNonNull (see
/// agreesWithFlowModel). The analysis is given budgets for the SAT solver
/// and the block visits; when one runs out, nothing is proven.
llvm::DenseSet<const Expr *>
proveNonNullByFlow(const FunctionDecl &FD, llvm::ArrayRef<const Expr *> Values,
                   NullabilityModel &Model, ASTContext &Ctx,
                   llvm::function_ref<bool(const Expr *)> IsDeclaredNonNull);

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORENULLABILITY_H
