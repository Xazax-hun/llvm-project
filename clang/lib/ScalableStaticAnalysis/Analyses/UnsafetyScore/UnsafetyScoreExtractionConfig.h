//===- UnsafetyScoreExtractionConfig.h --------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// What a project tells the UnsafetyScore extractor about its own library
// (`--ssaf-unsafety-config=<file>`, a YAML file): its smart pointers,
// guardians, static storage wrappers and types, allocators, boundary
// functions, extent views, callable wrappers, garbage-collected and owner
// classes. The keys and their meaning are described in UnsafetyScoreModel.md,
// "The project's library". Each translation unit records the fingerprint of
// the file (TranslationUnitFacts).
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREEXTRACTIONCONFIG_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREEXTRACTIONCONFIG_H

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/GlobPattern.h"
#include <optional>
#include <string>
#include <vector>

namespace clang {
class CXXMethodDecl;
class CXXRecordDecl;
class Expr;
class FunctionDecl;
class QualType;

namespace ssaf {
class SystemRoots;

struct ExtractionConfig {
  std::vector<std::string> NeverNull;
  std::vector<std::string> Trapped;
  std::vector<std::string> Nullable;
  std::vector<std::string> Guardians;
  std::vector<std::string> PointerAccessors = {"get"};
  /// Functions (literal operators among them) whose result only points into
  /// what their first argument points into, or designates: given a string
  /// literal, they give static storage.
  std::vector<std::string> StaticStorageWrappers;
  /// Functions that return a fresh allocation, as `malloc` does.
  std::vector<std::string> Allocators;
  /// Patterns (llvm::GlobPattern, `*` matching any characters, `::`
  /// included) of the functions that export nothing to their callers: what
  /// they do is charged in their bodies, as if their callers were not
  /// known, and their calls charge nothing (the project's allocator, say).
  std::vector<std::string> BoundaryFunctions;
  std::vector<llvm::GlobPattern> BoundaryPatterns;
  /// Classes that view elements they know the extent of, as `std::span`
  /// does (knowsExtent).
  std::vector<std::string> ExtentViews;
  /// Classes that hold a closure they are constructed from, as
  /// `std::function` does (isCallableWrapper).
  std::vector<std::string> CallableWrappers;
  /// Classes whose objects (and those of classes derived from them) a
  /// tracing garbage collector that scans the stack conservatively keeps
  /// alive while a pointer to them is in use (isGcManaged).
  std::vector<std::string> GcManagedTypes;
  /// Classes whose objects only hold pointers to static storage, wherever
  /// the object is (isFromStaticStorageType).
  std::vector<std::string> StaticStorageTypes;
  /// Classes trusted to keep alive what their pointer fields point to, as
  /// those annotated `[[gsl::Owner]]` are (Mechanism::OwnerInvariant).
  std::vector<std::string> OwnerTypes;
  /// The first 16 hexadecimal digits of the SHA-256 of the file.
  std::string Fingerprint;

  /// Parses the configuration \p Text read from \p Path.
  static llvm::Expected<ExtractionConfig> parse(llvm::StringRef Text,
                                                llvm::StringRef Path);
  static llvm::Expected<ExtractionConfig> load(llvm::StringRef Path);
};

/// What the extractor asks of an ExtractionConfig (nothing is configured if
/// it is null): the smart pointers, the guardians, the static storage
/// wrappers, the allocators (and the fresh allocations of system code), and
/// the boundary functions.
class SmartPointerKnowledge {
public:
  /// \p System tells which declarations are system code, whose allocation
  /// attributes are trusted (isFreshAllocation); none are without it.
  explicit SmartPointerKnowledge(const ExtractionConfig *C = nullptr,
                                 const SystemRoots *System = nullptr)
      : C(C), System(System) {}

  /// What the configuration says of a class.
  struct Kind {
    bool NeverNull = false;
    bool Trapped = false;
    bool Nullable = false;
    /// An extent view, a callable wrapper (not smart pointers).
    bool ExtentView = false;
    bool CallableWrapper = false;
    /// A class of gc_managed_types, or derived from one; a class of
    /// static_storage_types.
    bool GcManaged = false;
    bool StaticStorage = false;
    /// A class of owner_types.
    bool Owner = false;
    bool any() const { return NeverNull || Trapped || Nullable; }
  };
  Kind kindOf(const CXXRecordDecl *RD) const;

  /// \returns whether a value of type \p T (or what it references) views
  /// elements it knows the extent of: a `std::span`, a
  /// `std::basic_string_view`, or an extent view of the configuration. Who
  /// is given one can keep what it indexes through it in bounds.
  bool knowsExtent(QualType T) const;

  /// \returns whether \p RD holds a closure it is constructed from: a
  /// standard callable wrapper (`std::function`), or a callable wrapper of
  /// the configuration.
  bool isCallableWrapper(const CXXRecordDecl *RD) const;

  /// \returns whether what the value \p E points to (for a glvalue not of
  /// pointer type, the object it designates) is an object of a class of
  /// gc_managed_types, or of a class derived from one, by its type
  /// (Mechanism::GcManaged): the collector keeps it alive while the program
  /// has its address.
  bool isGcManaged(const Expr *E) const;

  /// \returns whether \p E, seen through copies and temporaries, is an
  /// object of a class of static_storage_types, or a value obtained from
  /// one: a field read of it, or the pointer or view a member function (a
  /// conversion, an operator) called on it returns. Every pointer such an
  /// object holds is static storage (Mechanism::StaticStorage), wherever
  /// the object is.
  bool isFromStaticStorageType(const Expr *E) const;

  /// \returns whether known-non-null follows the null checks of \p T or \p
  /// RD: a nullable pointer of the configuration.
  bool isFollowed(const CXXRecordDecl *RD) const { return kindOf(RD).Nullable; }
  bool isFollowed(QualType T) const;

  /// \returns whether \p MD, a member function of a smart pointer of the
  /// configuration, returns the pointer it holds or tells whether it is null
  /// without changing anything: an accessor (pointer_accessors), `->`, `*`,
  /// `!`, the conversion to `bool`.
  bool isObserver(const CXXMethodDecl *MD) const;

  /// What the configuration tells of the Null obligation of dereferencing
  /// \p Pointer, the result of `->` or of an accessor of a smart pointer:
  /// never null, trapped, or nothing; and the class it says so of.
  enum class Nullness { Unknown, NonNull, Trapped };
  struct PointerNullness {
    Nullness N = Nullness::Unknown;
    const CXXRecordDecl *Class = nullptr;
  };
  PointerNullness nullnessOf(const Expr *Pointer) const;

  /// \returns the argument of \p E, the temporaries holding its result looked
  /// through, if it calls a guardian of the configuration with a pointer
  /// (`protect(p)`, as null as `p`).
  const Expr *getGuarded(const Expr *E) const;

  /// \returns whether the configuration names \p FD a static storage
  /// wrapper.
  bool isStaticStorageWrapper(const FunctionDecl *FD) const {
    return roleOf(FD).StaticStorageWrapper;
  }

  /// \returns whether the configuration names \p FD a guardian.
  bool isGuardian(const FunctionDecl *FD) const { return roleOf(FD).Guardian; }

  /// \returns whether \p E, its parentheses looked through, is a fresh
  /// allocation: a non-placement `new` (or one placed in fresh allocations),
  /// a replaceable global `operator new`, `__builtin_operator_new`,
  /// `__builtin_malloc`, a function of system code declared
  /// `__attribute__((malloc))` or `alloc_size` or `strdup` (not `alloca`), the
  /// `allocate` of a standard allocator, or an allocator of the configuration,
  /// which \p Configured is then set to. The attributes of a function of the
  /// project are not trusted: nothing checks that it allocates.
  bool isFreshAllocation(const Expr *E,
                         const FunctionDecl **Configured = nullptr) const;

  /// \returns the first pattern of boundary_functions that matches \p FD,
  /// if any: \p FD is a boundary function.
  std::optional<llvm::StringRef> boundaryPattern(const FunctionDecl *FD) const;

private:
  /// \returns the class \p Pointer is got from by an observer, with it.
  const CXXRecordDecl *observedClass(const Expr *Pointer,
                                     const CXXMethodDecl **MD = nullptr) const;

  /// What the configuration names a function.
  struct Role {
    bool StaticStorageWrapper = false;
    bool Guardian = false;
    bool Allocator = false;
    /// The index of the first boundary pattern that matches it.
    std::optional<unsigned> Boundary;
  };
  Role roleOf(const FunctionDecl *FD) const;

  const ExtractionConfig *C;
  const SystemRoots *System;
  mutable llvm::DenseMap<const CXXRecordDecl *, Kind> Kinds;
  mutable llvm::DenseMap<const FunctionDecl *, Role> Roles;
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREEXTRACTIONCONFIG_H
