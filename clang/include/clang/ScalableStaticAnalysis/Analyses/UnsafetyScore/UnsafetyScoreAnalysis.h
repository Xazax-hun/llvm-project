//===- UnsafetyScoreAnalysis.h ----------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The whole-program step of the unsafety score: from the UnsafetyScore
// summaries of a link unit, the obligations the link unit is charged, each
// once. It does not depend on the configuration of a report (weights, which
// conditional mechanisms are in force, whether the exported API of the link
// unit may be called from outside, allowlists, components): a report applies
// those to UnsafetyScoreResult.
//
// Body obligations (those not exported) are deduplicated by their key
// (location, expansion, ordinal, category) across entities and translation
// units, keeping the worst copy (mergeVerdict).
//
// Exported obligations are charged where the callers provide what they depend
// on. Only caller-only obligations (isCallerOnly: Lifetime, Bounds, Cast,
// Union, Escape) are exported; the others (Null among them) are body
// obligations of the function that can check them. They are counted per
// parameter (ExportCounts): the exported obligations of F that depend on its
// parameter k, plus, for every call of G in F whose argument for j forwards k,
// those of (G, j) that the argument does not decide. Each chain of forwarding
// calls counts, so that `int g(int *p) { return deref(p) + deref(p); }` costs
// its callers two lifetime obligations, as `*p + *p` would: moving code into a
// helper must not lower the score. The counts are computed over the
// parameter-level graph once per class of obligations that a forwarding
// argument may decide (Lifetime Argument exports, Escape Argument exports,
// Into exports, the rest), callees first, one strongly connected component at a
// time: a component is treated as one inlined body, so each of its parameters
// gets what every parameter of the component exports plus what the edges
// leaving the component bring. This is linear and needs no fixpoint. What a
// forwarding argument conditionally knows (WebKit's rules) is not used: the
// callers of F decide what they pass.
//
// Each call is charged, once per parameter of the callee, the counts of that
// parameter (one shared row of UnsafetyScoreResult::Counts) with what its
// argument knows: Lifetime Argument exports are decided by Lifetime
// knowledge, or conditionally by WebKit's; Escape Argument exports by what
// the argument is (static storage); the other exports (Bounds, Cast, Union)
// are not decided by the call. Contract exports are never charged at
// calls (the Safe Buffers obligation of the call is their charge). An
// argument that forwards a parameter of the caller is charged only what it
// decides: the rest is the caller's. Into exports (stores into the object a
// method is called on) are decided by whether the object is storage of the
// caller's own (CallArgument::Into). The implicit object parameter of a
// method (ImplicitObjectParam) only takes Cast, Union and Into exports
// (ExportCounts::isForObject): an argument forwarding `this` (`helper(this)`)
// is charged the others at the call.
//
// The callers of a function may not all be known. Then the known calls are
// charged as usual and, for the unknown callers, a copy of what a call with
// nothing known would be charged (its caller-only exports) is charged at the
// definition of the function (Contract exports included):
//  - BodyFallback, when its address is taken, it is `main`, it overrides a
//    method of a system header, it is called by system code, or it is a
//    lambda that is not called at once (UnsafetyScoreEntitySummary::
//    AddressTaken), or it is a virtual method of an override family one of
//    whose methods has its address taken (a member pointer);
//  - ApiFallback, when code outside the link unit may call it
//  (FunctionVisibility::
//    External), so that a report can choose whether the exported API is
//    open. A function with Discardable or Internal visibility that no call
//    reaches from outside its strongly connected component of the call graph
//    and whose address is not taken is dead: nothing is charged for what it
//    exports.
// An external function whose body relies on parameters declared non-null
// (FunctionDefinition::TrustedParams) also has, for each of them, an
// ApiFallback charge of one Null obligation (ExportCounts::NullTrusted):
// callers outside the link unit convert their arguments uncharged. So does
// each declaration declared non-null that code outside the link unit may
// store to (UnsafetyScoreEntitySummary::OpenNonNull: an exported global, a
// field of an exported class), charged at the declaration to the entity
// defining it.
//
// Nullability across translation units: a declaration with external
// linkage is inconsistent if the summaries of the link unit have views of
// it (UnsafetyScoreEntitySummary::Views) with different shapes, or one
// joining several (see NullabilityView). A Null obligation whose verdict
// relies on an inconsistent declaration (Obligation::Assumes) is unsafe, and
// one unsafe Null body obligation is charged at each place where a view
// declaring something non-null sees it (NullabilityView::At), owned by the
// contributors with that view: what flowed from it may be trusted where
// nothing relies on it any more. These are charged where they are, not at
// the mismatching call or store, which the summaries do not locate.
//
// Checked annotations (see UnsafetyScore.h): for a parameter declared
// `noescape` whose annotation is trusted (FunctionDefinition::Annotations
// merged to AnnotationCheck::Checked), the Escape obligations the function
// exports as the parameter's very value (Argument exports for it) are
// charged in its body instead, before anything propagates, and what a call
// forwarding the parameter brings in Escape Argument exports does not
// propagate to it either: it is charged at that call (with what the
// argument decides), as an escape in the body would be. So a callee the link
// unit defines costs the same as one it does not define (whose escapes the
// call records as the caller's, CallSite::IfUnresolved). What the parameter
// points to, and Opaque exports, stay exported, as do the escapes of an
// annotation that is not trusted. Every such annotation is listed
// (UnsafetyScoreResult::Annotations) for reports.
//
// Lifetimebound (see UnsafetyScore.h): a body obligation decided by
// Mechanism::LifetimeBound trusts the `lifetimebound` annotations of its
// callee (Obligation::Trusts): if the link unit defines the callee, only if
// every such annotation of its definition merged to AnnotationCheck::Checked
// (a definition with none is not trusted); otherwise, unchecked, if a
// summary locates its declaration (TrustedDeclarations, as for
// Mechanism::UncheckedAnnotation; the charge's entity then has TrustedAt).
// An untrusted one is unsafe. An Argument export relying on such
// annotations is Opaque unless they are trusted, before anything
// propagates.
//
// Virtual calls: a call that may reach the overriders of the method it names
// charges what the worst method of its override family
// (VirtualMethodFamilyAnalysisResult::MethodFamilies) that has a definition
// exports, as if that one were inlined, and is a call of it (Override). The
// worst is the one bringing the most obligations, those the arguments of
// the call discharge or trap not counted, charged at the call or forwarded
// to the caller alike. Obligations are counted, not weighed: the weights are
// a report's, and what the choice brings propagates through the forwarding
// chains of the callers. The method must stay the worst whatever may still
// decide what it brings: the callers of the caller, of the Lifetime and
// Escape Argument and Into exports forwarded to them (each parameter of the
// caller reaching its callers by its own chains, maybe none), and the
// conditional mechanisms, of the Lifetime exports the call charges. If no
// method brings at least as much as each other in every such case, every
// method is charged, so that a chain of forwarding calls is never charged
// less than the same code inlined. Ties go to the method defined first by
// path, line and column, then by name, then by what it brings; only methods
// alike in all of these (specializations of a template) may be chosen by
// link order, which changes the attribution only. What each method brings
// counts its own virtual calls as charged: a method choosing its own worst
// override is costed after it, so the choices are recomputed until none
// changes, which ends because a choice only depends on the methods its call
// reaches (and is bounded by the number of functions). A virtual call that
// may reach its caller again (some method of the family is in the caller's
// component of the call graph, every virtual call reaching every method) is
// charged every method too, as the component is one inlined body: a
// recursion may dispatch to a different overrider each time. An allowlist
// covers a virtual call only if it covers every method of the family
// (Through). This assumes the link unit has every overrider. A virtual call
// whose callee has no family, or whose family has no definition, is charged
// as an indirect call.
//
// Indirect calls charge an IndirectCall record, which the report weighs as
// one call whose callee is not known; what the callee may do with its
// arguments is charged as obligations of the caller (see UnsafetyScore.h).
//
// Unresolved calls: the obligations a call records in case no function it
// may reach is defined in the link unit (CallSite::IfUnresolved) are
// charged when none is: a direct call whose callee has no summary with a
// definition, or a virtual call charged as an indirect call. Those the
// caller exports are added to its exports before they propagate, the
// others are charged as body obligations of the caller. A call that reaches
// a definition is charged what that function exports instead.
//
// Every charge is deduplicated by its key (origin, location, category,
// parameter). The callee is not part of the key, so that a call in a header to
// a function with internal linkage, seen in several translation units, is
// charged once (the callee is then left out if the copies disagree, so the
// result does not depend on the link order).
//
// What a report needs to attribute charges to functions and to apply an
// allowlist of trusted functions and classes:
//  - The charges made in code (body obligations, calls, indirect calls)
//    record the contributors whose copies of the code have them (Owners),
//    the union over the copies merged.
//  - The charges of exported obligations (calls, fallbacks) record which of
//    their counts the callee exports itself (Own) and the functions the rest
//    come from or passes through (Through): those that the parameter is
//    forwarded to, transitively, and the methods of an override family a
//    virtual call is charged (the worst, or every one). A
//    report may then trust what a trusted callee exports without trusting
//    what an untrusted function it forwards its parameter to exports. The
//    set is bounded (MaxThrough); a charge whose set is larger only has
//    ThroughTruncated.
//  - The same charges record the exported obligations their counts come
//    from (Sources): where each obligation that the callee exports, or that
//    a function its parameter is forwarded to exports, is, and how many of
//    the charged obligations it stands for (each chain of forwarding calls
//    counts). A report can then show where what a call pays for comes from
//    (a heat map). This is bounded too: the counts of a parameter are
//    decomposed by at most MaxThrough origins (parameters of functions), and
//    a charge lists at most MaxSources sources; past that, those with the
//    largest counts are kept (the first in order on a tie), and the rest has
//    no known origin, so the sources stand for fewer than the counts. Only
//    the slots a charge pays for (see forEachPart) have sources; merged
//    copies of a charge take, for each slot, the sources of the copy whose
//    count they take.
//  - The readable names (and files) the summaries give for those entities
//    (Entities), for reports to match allowlists against.
//  - The owner class whose annotation a body charge decided by
//    Mechanism::OwnerInvariant trusts (Trusts), and where it is defined, for
//    reports to list what each such class is credited. Trusting a class no
//    summary locates (UnsafetyScoreEntitySummary::OwnerInvariant) decides
//    nothing: the charge is unsafe.
//  - Likewise, the declaration outside the link unit whose annotation a
//    body charge decided by Mechanism::UncheckedAnnotation (or by
//    Mechanism::LifetimeBound, for a callee the link unit does not define)
//    trusts, named and
//    located by the summaries trusting it (UnsafetyScoreEntitySummary::
//    TrustedDeclarations, the first by path). Such a charge of an
//    unresolved call only exists if the call is charged as unresolved: a
//    call reaching a definition is charged what it exports, and its
//    annotations are checked ones.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREANALYSIS_H
#define LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREANALYSIS_H

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityId.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/AnalysisName.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/AnalysisResult.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <vector>

namespace clang::ssaf {

/// The location of an obligation, a call or a definition, as in the
/// summaries, with \c File an index into UnsafetyScoreResult::Files.
struct ChargeLocation {
  unsigned File = 0;
  unsigned Line = 0;
  unsigned Column = 0;
  uint64_t Expansion = 0;
  /// The ordinal of the obligation (for a category), or of the call.
  unsigned Ordinal = 0;

  auto asTuple() const {
    return std::tie(File, Line, Column, Expansion, Ordinal);
  }
  bool operator==(const ChargeLocation &O) const {
    return asTuple() == O.asTuple();
  }
  bool operator<(const ChargeLocation &O) const {
    return asTuple() < O.asTuple();
  }
};

/// How many exported obligations a charge stands for, by category and by how
/// they are exported, which says what may decide them at a call. Only
/// caller-only categories (isCallerOnly) are exported; the one Null slot
/// (NullTrusted) is only charged by API fallbacks.
struct ExportCounts {
  enum Slot : unsigned {
    LifetimeArgument,
    LifetimeOpaque,
    BoundsArgument,
    BoundsOpaque,
    /// Never charged at calls.
    BoundsContract,
    // Nothing at a call decides Cast and Union exports yet; their Argument
    // and Opaque slots are kept apart for what may decide them later.
    CastArgument,
    CastOpaque,
    UnionArgument,
    UnionOpaque,
    EscapeArgument,
    EscapeOpaque,
    /// Escapes into the object (ExportKind::Into), only exported for the
    /// implicit object parameter, or for a parameter designating the object
    /// a call forwarding it is made on.
    EscapeInto,
    /// Not an export: the Null obligation of a parameter declared non-null
    /// that the body of a function relies on (FunctionDefinition::
    /// TrustedParams), or of a declaration open to code outside the link
    /// unit (UnsafetyScoreEntitySummary::OpenNonNull), only in ApiFallback
    /// charges, for the conversions that code outside the link unit is not
    /// charged.
    NullTrusted,
    NumSlots
  };

  std::array<uint64_t, NumSlots> Counts = {};

  static ObligationCategory getCategory(Slot S);
  static ExportKind getKind(Slot S);
  /// \returns the slot of obligations of category \p C exported as \p K,
  /// none if they cannot be exported (see isCallerOnly).
  static std::optional<Slot> getSlot(ObligationCategory C, ExportKind K);
  static llvm::StringRef getName(Slot S);
  /// \returns whether the exports in slot \p S that a call forwarding its
  /// caller's `this` brings are the caller's (exported for its implicit
  /// object parameter): Cast and Union exports (isExportedForObject), and
  /// escapes into the object. The others are charged at the call.
  static bool isForObject(Slot S);

  uint64_t &operator[](Slot S) { return Counts[S]; }
  uint64_t operator[](Slot S) const { return Counts[S]; }
  bool empty() const;
  /// Adds \p Other, saturating.
  void add(const ExportCounts &Other);

  bool operator==(const ExportCounts &O) const { return Counts == O.Counts; }
  bool operator<(const ExportCounts &O) const { return Counts < O.Counts; }
};

/// Why an obligation is charged where it is.
enum class ChargeOrigin : uint8_t {
  /// An obligation of a body that is not exported.
  Body,
  /// The exported obligations of the callee charged at a call.
  Call,
  /// The exported obligations of a function whose callers are not all known
  /// in the link unit, charged at its definition for its unknown callers.
  BodyFallback,
  /// Likewise, for a function that code outside the link unit may call; a
  /// report counts them only if it treats the exported API as open.
  ApiFallback,
  /// A call whose callee is not known.
  IndirectCall,
};

llvm::StringRef toString(ChargeOrigin O);
std::optional<ChargeOrigin> chargeOriginFromString(llvm::StringRef Name);

/// One charge of the link unit.
struct ChargedObligation {
  ChargeOrigin Origin = ChargeOrigin::Body;
  /// The obligation (Body), the call (Call, IndirectCall), or the definition
  /// of the function (BodyFallback, ApiFallback; the declaration, for an
  /// OpenNonNull ApiFallback).
  ChargeLocation At;

  /// Body: the obligation.
  ObligationCategory Category = ObligationCategory::Null;
  /// Body: what decides the obligation whatever the configuration.
  Mechanism By = Mechanism::None;
  /// Body: what conditional mechanisms decide, as Obligation::Conditional.
  /// Call: what they decide about the Lifetime Argument exports.
  std::vector<ConditionalVerdict> Conditional;
  /// Body: the entity whose annotation the verdict trusts, as
  /// Obligation::Trusts (the smallest, when copies trust several
  /// specializations of a template).
  std::optional<EntityId> Trusts;

  /// Call: the callee the call names; the fallbacks: the function (or, for
  /// the declaration of an OpenNonNull charge, the variable or class). Left
  /// out when copies of the charge disagree.
  std::optional<EntityId> Callee;
  /// Call: for a virtual call charged what one method of the override family
  /// exports, that method, the worst. Left out when copies of the charge
  /// disagree.
  std::optional<EntityId> Override;
  /// Call and the fallbacks: the parameter the counts are for; none for the
  /// exports that depend on no single parameter (and Contract exports).
  std::optional<unsigned> Param;
  /// Call and the fallbacks: the index of their ExportCounts in
  /// UnsafetyScoreResult::Counts.
  unsigned Counts = 0;
  /// Call: what decides the Lifetime Argument exports.
  Mechanism LifetimeBy = Mechanism::None;
  /// Call: what decides the Escape Argument exports.
  Mechanism EscapeBy = Mechanism::None;
  /// Call: what decides the Escape Into exports.
  Mechanism IntoBy = Mechanism::None;
  /// Call: the parameter of the caller the argument forwards. Only what the
  /// argument decides is charged at the call; the rest is the caller's.
  std::optional<unsigned> Forwards;

  /// Body, Call and IndirectCall: the index in UnsafetyScoreResult::Owners
  /// of the contributors whose code has the obligation or the call: every
  /// copy of it, e.g. each instantiation of a template, or each copy of a
  /// function with internal linkage in a header. A report attributes the
  /// charge to them (top functions, allowlists). The fallbacks have none:
  /// their Callee is the function.
  std::optional<unsigned> Owners;

  /// Call and the fallbacks: the index in UnsafetyScoreResult::Counts of the
  /// part of Counts that the callee exports itself, if not all of it.
  std::optional<unsigned> Own;
  /// Call and the fallbacks: the index in UnsafetyScoreResult::Owners of the
  /// functions the rest of Counts comes from or passes through, if any.
  std::optional<unsigned> Through;
  /// Call and the fallbacks: there are more such functions than MaxThrough,
  /// which Through does not list.
  bool ThroughTruncated = false;
  /// Call and the fallbacks: the index in UnsafetyScoreResult::Sources of
  /// the exported obligations its counts come from, if known.
  std::optional<unsigned> Sources;

  /// What identifies a charge. A fallback is that of its function: the
  /// specializations of a template, say, share their definition's location.
  auto key() const {
    bool Fallback = Origin == ChargeOrigin::BodyFallback ||
                    Origin == ChargeOrigin::ApiFallback;
    return std::make_tuple(Origin, At, Category, Param,
                           Fallback ? Callee : std::nullopt);
  }

  bool operator==(const ChargedObligation &O) const {
    return std::tie(Origin, At, Category, By, Conditional, Trusts, Callee,
                    Override, Param, Counts, LifetimeBy, EscapeBy, IntoBy,
                    Forwards, Owners, Own, Through, ThroughTruncated,
                    Sources) ==
           std::tie(O.Origin, O.At, O.Category, O.By, O.Conditional, O.Trusts,
                    O.Callee, O.Override, O.Param, O.Counts, O.LifetimeBy,
                    O.EscapeBy, O.IntoBy, O.Forwards, O.Owners, O.Own,
                    O.Through, O.ThroughTruncated, O.Sources);
  }
};

/// Where some of the obligations a call or a fallback charges come from: an
/// obligation that a function exports.
struct ChargeSource {
  /// Where the exported obligation is, as in the summary of the function.
  ChargeLocation At;
  ExportCounts::Slot Slot = ExportCounts::LifetimeArgument;
  /// The function that exports it.
  EntityId Function;
  /// How many of the obligations of the slot that the charge counts it
  /// stands for: one per chain of forwarding calls from the charge to it.
  /// Saturating, as the counts.
  uint64_t Count = 0;

  auto asTuple() const { return std::tie(At, Slot, Function, Count); }
  bool operator==(const ChargeSource &O) const {
    return asTuple() == O.asTuple();
  }
  bool operator<(const ChargeSource &O) const {
    return asTuple() < O.asTuple();
  }
};

/// One part of a charge: obligations of one category with one verdict.
struct ChargePart {
  uint64_t Count = 0;
  /// How many of them the callee of a call or of a fallback exports itself;
  /// all of them for a body obligation.
  uint64_t Own = 0;
  ObligationCategory Category = ObligationCategory::Null;
  /// What decides them whatever the configuration and if conditional
  /// mechanisms are in force, as Obligation::By and Obligation::Conditional.
  Mechanism By = Mechanism::None;
  llvm::ArrayRef<ConditionalVerdict> Conditional;
  /// The slot of the counts they are, for a call or a fallback.
  std::optional<ExportCounts::Slot> Slot;
};

/// An entity the charges refer to, as its summary names it.
struct ChargedEntity {
  EntityId Id;
  /// UnsafetyScoreEntitySummary::ReadableName.
  std::string Name;
  /// UnsafetyScoreEntitySummary::NameFile, an index into
  /// UnsafetyScoreResult::Files.
  std::optional<unsigned> File;
  bool Internal = false;
  /// UnsafetyScoreEntitySummary::OwnerInvariant, with File an index into
  /// UnsafetyScoreResult::Files: where a class charges trust is defined.
  std::optional<DeclarationLocation> OwnerInvariant = std::nullopt;
  /// For a declaration whose annotations charges trust unchecked
  /// (Mechanism::UncheckedAnnotation): where it is declared, the first by
  /// path of where the contributors trusting it see it
  /// (UnsafetyScoreEntitySummary::TrustedDeclarations, which also give its
  /// name), with File an index into UnsafetyScoreResult::Files.
  std::optional<DeclarationLocation> TrustedAt = std::nullopt;
  /// With TrustedAt: it holds the pointer to a function or block called,
  /// whose callee is not known (TrustedDeclaration::Holder), rather than
  /// being a function outside the link unit.
  bool TrustedHolder = false;

  bool operator==(const ChargedEntity &O) const {
    return std::tie(Id, Name, File, Internal, OwnerInvariant, TrustedAt,
                    TrustedHolder) == std::tie(O.Id, O.Name, O.File, O.Internal,
                                               O.OwnerInvariant, O.TrustedAt,
                                               O.TrustedHolder);
  }
};

/// System roots that translation units of the link unit trusted
/// (TranslationUnitFacts::SystemRoots), and how many did.
struct SystemRootSet {
  std::vector<SystemRoot> Roots;
  unsigned TranslationUnits = 0;

  bool operator==(const SystemRootSet &O) const {
    return Roots == O.Roots && TranslationUnits == O.TranslationUnits;
  }
};

/// An annotation of a function definition whose credit depends on a warning
/// checking it, as the definitions of the link unit checked it together
/// (FunctionDefinition::Annotations, merged across translation units).
struct AnnotationRecord {
  /// The function whose definition is annotated; UnsafetyScoreResult names
  /// it.
  EntityId Function;
  /// With At.File an index into UnsafetyScoreResult::Files.
  CheckedAnnotation Annotation;

  bool operator==(const AnnotationRecord &O) const {
    return Function == O.Function && Annotation == O.Annotation;
  }
};

struct UnsafetyScoreResult final : AnalysisResult {
  static AnalysisName analysisName() {
    return AnalysisName("UnsafetyScoreResult");
  }

  /// The files the charges refer to, sorted.
  std::vector<std::string> Files;

  /// The counts the charges share, sorted and unique.
  std::vector<ExportCounts> Counts;

  /// The sets of contributors the charges share (ChargedObligation::Owners),
  /// each sorted, sorted and unique.
  std::vector<std::vector<EntityId>> Owners;

  /// The entities that own charges, are their callees, are in their Through
  /// sets, export their Sources, are trusted by them or have Annotations,
  /// and that have a summary (or, trusted unchecked, a TrustedDeclaration),
  /// sorted by id.
  std::vector<ChargedEntity> Entities;

  /// The sets of sources the charges share (ChargedObligation::Sources),
  /// each sorted, sorted and unique.
  std::vector<std::vector<ChargeSource>> Sources;

  /// Every charge once, sorted by key.
  std::vector<ChargedObligation> Charges;

  /// The distinct sets of system roots the translation units of the link
  /// unit used, each with how many used it, sorted by roots: more than one
  /// if they did not all trust the same code. The translation units are
  /// counted by their marker entities (TranslationUnitMarkerUSR).
  std::vector<SystemRootSet> SystemRoots;

  /// The annotations of the function definitions of the link unit whose
  /// credit depends on a warning checking them, trusted (Checked) or not,
  /// sorted by function, then by key. What an untrusted one would have
  /// discharged is charged.
  std::vector<AnnotationRecord> Annotations;

  /// The most functions a Through set lists, and the most origins the
  /// counts of a parameter are decomposed by.
  static constexpr unsigned MaxThrough = 64;
  /// The most sources a charge lists.
  static constexpr unsigned MaxSources = 256;

  /// Calls \p Fn for each part of \p C that counts in one category with one
  /// verdict. Nothing for an IndirectCall.
  void forEachPart(const ChargedObligation &C,
                   llvm::function_ref<void(const ChargePart &)> Fn) const;

  /// Likewise, with the number of obligations, their category, and what
  /// decides them.
  void
  forEachPart(const ChargedObligation &C,
              llvm::function_ref<void(uint64_t, ObligationCategory, Mechanism,
                                      llvm::ArrayRef<ConditionalVerdict>)>
                  Fn) const;

  /// \returns the entity \p Id, if the result names it.
  const ChargedEntity *getEntity(EntityId Id) const;

  bool operator==(const UnsafetyScoreResult &O) const {
    return Files == O.Files && Counts == O.Counts && Owners == O.Owners &&
           Entities == O.Entities && Sources == O.Sources &&
           Charges == O.Charges && SystemRoots == O.SystemRoots &&
           Annotations == O.Annotations;
  }
};

} // namespace clang::ssaf

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREANALYSIS_H
