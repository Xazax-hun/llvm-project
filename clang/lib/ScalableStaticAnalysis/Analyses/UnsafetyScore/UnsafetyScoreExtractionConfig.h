//===- UnsafetyScoreExtractionConfig.h --------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// What a project tells the UnsafetyScore extractor about its own library
// (`--ssaf-unsafety-config=<file>`): the smart pointers whose dereferences
// cannot be null, or trap if null, or whose null checks known-non-null
// follows, and the functions returning a guardian of their argument. The
// knowledge of the standard library is built in; that of a project is not:
//
//   version: 1
//   never_null_pointers: [ "WTF::Ref" ]     # what ->, * and the accessors
//                                           # return is never null
//   trapped_pointers: [ "WTF::CheckedPtr" ] # operator-> traps on null
//   nullable_pointers: [ "WTF::RefPtr" ]    # followed like std::shared_ptr
//   guardians: [ "WTF::protect" ]           # f(p) is as null as p, and
//                                           # guards p (WebKit's rules)
//   pointer_accessors: [ "get", "ptr" ]     # default: [ "get" ]
//   static_storage_wrappers:                # f(x) points into what x does
//     [ "WTF::unsafeSpan", "WTF::operator\"\"_s" ]
//
// Names are qualified, without template arguments. Each translation unit
// records the fingerprint of the file and the entries it used to decide an
// obligation (TranslationUnitFacts), which reports list.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREEXTRACTIONCONFIG_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREEXTRACTIONCONFIG_H

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"
#include <set>
#include <string>
#include <vector>

namespace clang {
class CXXMethodDecl;
class CXXRecordDecl;
class Expr;
class FunctionDecl;
class QualType;

namespace ssaf {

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
  /// The first 16 hexadecimal digits of the SHA-256 of the file.
  std::string Fingerprint;

  /// Parses the configuration \p Text read from \p Path.
  static llvm::Expected<ExtractionConfig> parse(llvm::StringRef Text,
                                                llvm::StringRef Path);
  static llvm::Expected<ExtractionConfig> load(llvm::StringRef Path);
};

/// What known-non-null and the Null obligations of dereferences may use of
/// an ExtractionConfig (none if it is null), recording which entries decide
/// something.
class SmartPointerKnowledge {
public:
  explicit SmartPointerKnowledge(const ExtractionConfig *C = nullptr) : C(C) {}

  /// What the configuration says of a class.
  struct Kind {
    bool NeverNull = false;
    bool Trapped = false;
    bool Nullable = false;
    bool any() const { return NeverNull || Trapped || Nullable; }
  };
  Kind kindOf(const CXXRecordDecl *RD) const;
  /// \returns the qualified name of \p RD, of its template for a
  /// specialization, as entries name it.
  static std::string className(const CXXRecordDecl *RD);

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
  /// never null, trapped, or nothing.
  enum class Nullness { Unknown, NonNull, Trapped };
  Nullness nullnessOf(const Expr *Pointer) const;

  /// \returns the argument of \p E, the temporaries holding its result looked
  /// through, if it calls a guardian of the configuration with a pointer
  /// (`protect(p)`, as null as `p`).
  const Expr *getGuarded(const Expr *E) const;
  /// \returns the guardian \p E calls, and its argument in \p Arg.
  const FunctionDecl *getGuardian(const Expr *E,
                                  const Expr **Arg = nullptr) const;

  /// \returns the entry of the configuration naming \p FD a static storage
  /// wrapper (as "static_storage_wrapper name"), if it does; empty otherwise.
  std::string staticStorageWrapperEntry(const FunctionDecl *FD) const;

  /// \returns the entry of the configuration naming \p FD a guardian (as
  /// "guardian name"), if it does; empty otherwise.
  std::string guardianEntry(const FunctionDecl *FD) const;

  /// \returns the entry of the configuration (as "kind name") that tells
  /// what the dereference of \p Pointer is (never_null, trapped), or, if \p
  /// Checked, that lets a null check decide it (nullable, guardian); empty if
  /// none.
  std::string entryOf(const Expr *Pointer, bool Checked = false) const;

  /// Notes that the entry \p Entry decided an obligation.
  void noteUsed(std::string Entry) const {
    if (!Entry.empty())
      Used.insert(std::move(Entry));
  }
  const std::set<std::string> &used() const { return Used; }

private:
  /// \returns the class \p Pointer is got from by an observer, with it.
  const CXXRecordDecl *observedClass(const Expr *Pointer,
                                     const CXXMethodDecl **MD = nullptr) const;

  const ExtractionConfig *C;
  mutable llvm::DenseMap<const CXXRecordDecl *, Kind> Kinds;
  mutable std::set<std::string> Used;
};

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREEXTRACTIONCONFIG_H
