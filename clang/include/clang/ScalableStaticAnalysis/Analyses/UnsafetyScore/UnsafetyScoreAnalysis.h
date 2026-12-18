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
// once. It does not depend on the configuration of a report (weights,
// conditional mechanisms, whether the exported API is open, allowlists,
// components): a report applies those to UnsafetyScoreResult.
//
// The rules are described in UnsafetyScoreModel.md ("Where obligations are
// charged", "Deduplication"). Body obligations are deduplicated by their key,
// keeping the worst copy. Exported obligations are counted per parameter
// (ExportCounts) and charged at each call with what its argument decides, and
// as fallbacks at the definition for unknown callers.
//
// The counts are computed over the parameter-level graph once per class of
// obligations a forwarding argument may decide (Lifetime Argument, Escape
// Argument, Into, the rest), callees first, one strongly connected component
// at a time: a component is treated as one inlined body, so each of its
// parameters gets what every parameter of the component exports plus what the
// edges leaving it bring, capped at one obligation per slot. This is linear
// and needs no fixpoint. What a forwarding argument conditionally knows
// (WebKit's rules) is not used: the callers decide what they pass. The node of
// a parameter of a virtual method family joins those of its methods, so a
// family costs the per-slot maximum of its methods, recursion through the
// family included.
//
// The callee is not part of the key of a charge, so a call in a header to an
// internal-linkage function seen in several translation units is charged once;
// the callee is left out if the copies disagree, so the result does not depend
// on the link order.
//
// For reports, the charges record the entities whose copies of the code have
// them (Owners), the callee of calls, the functions whose Bounds, Cast and
// Union exports they are (Roots, so trusting those covers every level of
// forwarding), the readable names of entities, the defined functions, and the
// owner classes and declarations whose annotations they trust (Trusts).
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

/// Why an obligation is charged where it is.
enum class ChargeOrigin : uint8_t {
  /// An obligation of a body that is not exported.
  Body,
  /// The exported obligations of the callee charged at a call.
  Call,
  /// The exported obligations of a function whose callers are not all known
  /// in the link unit, charged at its definition for its unknown callers;
  /// also the Bounds obligations its calls bring for a view parameter, which
  /// are the function's own.
  BodyFallback,
  /// Likewise, for a function that code outside the link unit may call; a
  /// report counts them only if it treats the exported API as open.
  ApiFallback,
  /// A call whose callee is not known.
  IndirectCall,
};

llvm::StringRef toString(ChargeOrigin O);
std::optional<ChargeOrigin> chargeOriginFromString(llvm::StringRef Name);

/// The slots of ExportCounts whose charges record their roots
/// (ChargedObligation::Roots): those no call decides, so that an export
/// comes unchanged from the functions whose own obligations it is.
inline constexpr ExportCounts::Slot RootedSlots[] = {
    ExportCounts::Bounds, ExportCounts::Cast, ExportCounts::Union};
constexpr unsigned NumRootedSlots = std::size(RootedSlots);

/// \returns the index in RootedSlots of the slot \p S, or of the slot of
/// category \p C, if any.
std::optional<unsigned> getRootedSlot(ExportCounts::Slot S);
std::optional<unsigned> getRootedSlot(ObligationCategory C);

/// At most how many roots a slot of a charge records: a slot with more is
/// recorded with none, and no allowlist covers it by its roots.
constexpr unsigned MaxRoots = 16;

/// One charge of the link unit.
struct ChargedObligation {
  ChargeOrigin Origin = ChargeOrigin::Body;
  /// The obligation (Body), the call (Call, IndirectCall), or the definition
  /// of the function (BodyFallback, ApiFallback).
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
  /// specializations of a template). Call: the declaration whose `noescape`
  /// decides the Escape Argument exports of a callee that is not known
  /// (EscapeBy is UncheckedAnnotation, CallArgument::NoEscape).
  std::optional<EntityId> Trusts;

  /// Call: the callee the call names, left out when copies of the charge
  /// disagree. A fallback of a function without a definition: the function
  /// (the other fallbacks name theirs in Owners).
  std::optional<EntityId> Callee;
  /// Call and the fallbacks: the parameter the counts are for.
  std::optional<unsigned> Param;
  /// Call and the fallbacks: the index of their ExportCounts in
  /// UnsafetyScoreResult::Counts.
  unsigned Counts = 0;
  /// Call: what decides the Lifetime Argument exports.
  Mechanism LifetimeBy = Mechanism::None;
  /// Call: the owner class whose invariant decides them (LifetimeBy is
  /// OwnerInvariant, CallArgument::Owner).
  std::optional<EntityId> LifetimeTrusts;
  /// Call: what decides the Escape Argument exports (for a callee that is
  /// not known, UncheckedAnnotation if a `noescape` trusted unchecked does).
  Mechanism EscapeBy = Mechanism::None;
  /// Call: what decides the Escape Into exports.
  Mechanism IntoBy = Mechanism::None;
  /// Call: what decides the Lifetime and Escape Opaque exports
  /// (CallArgument::Opaque).
  Mechanism OpaqueBy = Mechanism::None;
  /// Call: the parameter of the caller the argument forwards. Only what the
  /// argument decides is charged at the call; the rest is the caller's.
  std::optional<unsigned> Forwards;

  /// Body, Call and IndirectCall: the index in UnsafetyScoreResult::Owners
  /// of the contributors whose code has the obligation or the call: every
  /// copy of it, e.g. each instantiation of a template, or each copy of a
  /// function with internal linkage in a header. A report attributes the
  /// charge to them (top functions, allowlists). The fallbacks: the
  /// functions defined where it is charged, e.g. each specialization of a
  /// template, or each copy of a lambda in a header.
  std::optional<unsigned> Owners;

  /// Call and the fallbacks: for each of RootedSlots that the charge pays,
  /// the index in UnsafetyScoreResult::Owners of its roots: the functions
  /// whose own exported obligations (not what their calls bring) the slot
  /// comes from, through the forwarding calls; none if they are more than
  /// MaxRoots, or include what a callee that is not known may do. A report
  /// allowlisting every root of a slot allowlists the slot, wherever it is
  /// charged: an allowlisted `dynamicDowncast` inside a helper covers the
  /// calls of the helper.
  std::array<std::optional<unsigned>, NumRootedSlots> Roots = {};

  /// What identifies a charge. A fallback is that of its definition: the
  /// specializations of a template, say, share their definition's location,
  /// and are charged once. A function without a definition has no location:
  /// its fallback is keyed by the function.
  auto key() const {
    bool Fallback = Origin == ChargeOrigin::BodyFallback ||
                    Origin == ChargeOrigin::ApiFallback;
    return std::make_tuple(Origin, At, Category, Param,
                           Fallback ? Callee : std::nullopt);
  }

  bool operator==(const ChargedObligation &O) const {
    return std::tie(Origin, At, Category, By, Conditional, Trusts, Callee,
                    Param, Counts, LifetimeBy, LifetimeTrusts, EscapeBy, IntoBy,
                    OpaqueBy, Forwards, Owners, Roots) ==
           std::tie(O.Origin, O.At, O.Category, O.By, O.Conditional, O.Trusts,
                    O.Callee, O.Param, O.Counts, O.LifetimeBy, O.LifetimeTrusts,
                    O.EscapeBy, O.IntoBy, O.OpaqueBy, O.Forwards, O.Owners,
                    O.Roots);
  }
};

/// One part of a charge: an obligation of one category with one verdict.
struct ChargePart {
  ObligationCategory Category = ObligationCategory::Null;
  /// What decides it whatever the configuration and if conditional
  /// mechanisms are in force, as Obligation::By and Obligation::Conditional.
  Mechanism By = Mechanism::None;
  llvm::ArrayRef<ConditionalVerdict> Conditional;
};

/// An entity the charges refer to, as its summary names it.
struct ChargedEntity {
  EntityId Id;
  /// The file of the definition of a function, or of a class (where an owner
  /// class is defined), or where a declaration trusted unchecked is
  /// declared: an index into UnsafetyScoreResult::Files.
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
  /// It is a function the scored code of the link unit defines (its summary
  /// has a FunctionDefinition, File its file), charged or not: reports count
  /// those.
  bool Defined = false;

  bool operator==(const ChargedEntity &O) const {
    return std::tie(Id, File, Internal, OwnerInvariant, TrustedAt,
                    TrustedHolder, Defined) ==
           std::tie(O.Id, O.File, O.Internal, O.OwnerInvariant, O.TrustedAt,
                    O.TrustedHolder, O.Defined);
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

/// An annotation of a function definition reports list, as the definitions
/// of the link unit have it together (FunctionDefinition::Annotations,
/// merged across translation units).
struct AnnotationRecord {
  /// The function whose definition is annotated; UnsafetyScoreResult names
  /// it.
  EntityId Function;
  /// Where the function is defined, with File an index into
  /// UnsafetyScoreResult::Files.
  DeclarationLocation At;
  CheckedAnnotation Annotation;

  bool operator==(const AnnotationRecord &O) const {
    return Function == O.Function && At == O.At && Annotation == O.Annotation;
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

  /// The sets of contributors the charges share (ChargedObligation::Owners,
  /// ChargedObligation::Roots), each sorted, sorted and unique.
  std::vector<std::vector<EntityId>> Owners;

  /// The entities that own charges, are their callees, are trusted by them
  /// or have Annotations, and that have a summary (or, trusted unchecked, a
  /// TrustedDeclaration), and the functions the link unit defines
  /// (ChargedEntity::Defined), sorted by id.
  std::vector<ChargedEntity> Entities;

  /// Every charge once, sorted by key.
  std::vector<ChargedObligation> Charges;

  /// The distinct sets of system roots the translation units of the link
  /// unit used, each with how many used it, sorted by roots: more than one
  /// if they did not all trust the same code. The translation units are
  /// counted by their marker entities (TranslationUnitMarkerUSR).
  std::vector<SystemRootSet> SystemRoots;

  /// How many translation units define signed overflow to wrap
  /// (TranslationUnitFacts::SignedOverflowDefined, -fwrapv), counted by their
  /// marker entities: they have no Overflow obligation.
  unsigned SignedOverflowDefined = 0;

  /// How many translation units drop the aliasing rules
  /// (TranslationUnitFacts::RelaxedAliasing, -fno-strict-aliasing), counted
  /// by their marker entities.
  unsigned RelaxedAliasing = 0;

  /// The fingerprints of the extraction configurations of the translation
  /// units (TranslationUnitFacts::ExtractionConfig), each with how many used
  /// it: those not counted used none.
  std::map<std::string, unsigned> ExtractionConfigs;

  /// The annotations of the function definitions of the link unit that
  /// reports list, trusted or not, each located where its function is
  /// defined, sorted by function, then by key. What an untrusted one would
  /// have discharged is charged.
  std::vector<AnnotationRecord> Annotations;

  /// Calls \p Fn for each part of \p C: one obligation of one category with
  /// one verdict. Nothing for an IndirectCall.
  void forEachPart(const ChargedObligation &C,
                   llvm::function_ref<void(const ChargePart &)> Fn) const;

  /// \returns the entity \p Id, if the result names it.
  const ChargedEntity *getEntity(EntityId Id) const;

  bool operator==(const UnsafetyScoreResult &O) const {
    return Files == O.Files && Counts == O.Counts && Owners == O.Owners &&
           Entities == O.Entities && Charges == O.Charges &&
           SystemRoots == O.SystemRoots &&
           SignedOverflowDefined == O.SignedOverflowDefined &&
           RelaxedAliasing == O.RelaxedAliasing &&
           ExtractionConfigs == O.ExtractionConfigs &&
           Annotations == O.Annotations;
  }
};

} // namespace clang::ssaf

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREANALYSIS_H
