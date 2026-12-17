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
// those of (G, j) that the argument does not decide, keeping at most one
// obligation in each slot (ExportCounts::capPerSlot: an Argument and an Opaque
// export of a category are kept apart, the callers deciding the one and not
// the other). Were every chain of forwarding calls counted, as if every call
// were inlined, the counts would multiply along the paths of the call graph;
// capped, a parameter costs each call at most one obligation of each slot, as
// a parameter whose callee-checkable obligations the function checks once
// does: `int g(int *p) { return deref(p) + deref(p); }` costs each call one
// lifetime obligation, as `*p + *p` does. (Of its own Bounds, Cast and Union
// obligations, which no call decides, the extractor exports the first for each
// parameter and leaves the others in the body.) A call still pays what the
// callee exports for each of its arguments, so two calls of g with locals cost
// two. The counts are computed over the
// parameter-level graph once per class of obligations that a forwarding
// argument may decide (Lifetime Argument exports, Escape Argument exports,
// Into exports, the rest), callees first, one strongly connected component at a
// time: a component is treated as one inlined body, so each of its parameters
// gets what every parameter of the component exports plus what the edges
// leaving the component bring, capped. This is linear and needs no fixpoint.
// What a forwarding argument conditionally knows (WebKit's rules) is not used:
// the callers of F decide what they pass.
//
// Each call is charged, once per parameter of the callee, the counts of that
// parameter (one shared row of UnsafetyScoreResult::Counts) with what its
// argument knows: Lifetime Argument exports are decided by Lifetime
// knowledge, or conditionally by WebKit's; what lifetime safety credits
// (Mechanism::LifetimeSafety) only if the analysis vouches for the callee
// and for every function the exports of the parameter come from through
// forwarding calls (FunctionDefinition::LifetimeVouched; a callee that is
// not known needs nothing), computed with the counts of the Lifetime
// Argument exports; Escape Argument exports by what
// the argument is (static storage); the other exports (Bounds, Cast, Union)
// are not decided by the call. An argument that forwards a parameter of the
// caller is charged only what it decides: the rest is the caller's. Into
// exports (stores into the object a method is called on) are decided by whether
// the object is storage of the caller's own (CallArgument::Into). The implicit
// object parameter of a method (ImplicitObjectParam) only takes Cast and Into
// exports (ExportCounts::isForObject): an argument forwarding `this`
// (`helper(this)`) is charged the others at the call, but for the Lifetime
// Argument exports of a parameter it initializes (the lifetime of `this`
// itself, charged where the callers name the object).
//
// The callers of a function may not all be known. Then the known calls are
// charged as usual and, for the unknown callers, a copy of what a call with
// nothing known would be charged (its caller-only exports) is charged at the
// definition of the function:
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
// A fallback is charged once per definition, as exports are charged per call
// rather than per specialization: the specializations of a template (or of
// a lambda in one), which share the location of its definition, and the
// copies of a function local to its translation unit in a header, are
// charged one fallback for each parameter, the per-slot maximum of theirs,
// owned by all of them.
//
// Checked annotations (UnsafetyScoreModel.md, Annotations): for a parameter
// declared `noescape` whose annotation is trusted
// (FunctionDefinition::Annotations, CheckedAnnotation::Trusted), the Escape
// obligations the function exports as the parameter's very value (Argument
// exports for it) are charged in its body instead, before anything propagates,
// and what a call forwarding the parameter brings in Escape Argument exports
// does not propagate to it either: it is charged at that call (with what the
// argument decides), as an escape in the body would be. So a callee the link
// unit defines costs the same as one it does not define (whose escapes are
// charged at the call, see below). What the parameter
// points to, and Opaque exports, stay exported, as do the escapes of an
// annotation that is not trusted. Every such annotation is listed
// (UnsafetyScoreResult::Annotations) for reports.
//
// Virtual calls: a call that may reach the overriders of the method it names
// charges, for each parameter, the per-slot maximum of what the methods of
// its override family (VirtualMethodFamilyAnalysisResult::MethodFamilies)
// with a summary export for it, each counted with its own calls (virtual
// ones included), as if the worst of them for each slot were inlined. It is
// computed with the other
// counts: the node of a parameter of the family joins those of the methods.
// Where that makes a cycle (a method calling its own family, a decorator, a
// composite), the component is one inlined body, as for a direct
// recursion: each of its nodes gets what its nodes export, once, what the
// calls leaving it bring, and, for each family node in it, the per-slot
// maximum of what the methods outside the component bring. So a method
// that only delegates to its family costs what the family does, and a
// method that discharges what others export does not lower what the call
// is charged.
// Obligations are counted, not weighed: the weights are a report's. An
// allowlist covers a virtual call if it covers the method the call names.
// This assumes the link unit has every overrider. A virtual call whose
// callee has no family, or whose family has no definition, is charged as
// an indirect call.
//
// Indirect calls charge an IndirectCall record, which the report weighs as
// one call whose callee is not known.
//
// Calls of unknown callees (UnsafetyScoreModel.md, Virtual, indirect and
// unresolved calls): a call that may reach no
// function the link unit defines (an indirect call, a virtual call charged
// as one, a direct call whose callee has no summary with a definition) is
// charged, for each argument recording what it passes
// (CallArgument::IfUnknown), what any callee may do with it: as a call of a
// callee whose parameter exports one Lifetime, one Bounds and one Escape
// Argument obligation (for a pointer), or one Escape
// Argument obligation (for a reference), decided by what the argument knows
// as for a known callee, its Escape also by a `noescape` trusted unchecked
// (CallArgument::NoEscape, Mechanism::UncheckedAnnotation, naming the
// declaration in the charge's Trusts, if a summary locates it). An argument
// forwarding a parameter of the caller exports what it does not decide, as
// for a known callee. The declaration such a call names, if it says the
// result is non-null, is listed as trusted with a Null obligation of the
// caller at the call, decided by Mechanism::UncheckedAnnotation, which the
// extractor records; the obligation is dropped if the function has a
// definition that charges its returns for it (FunctionDefinition::
// NonNullReturn: where it is defined, it is declared to return non-null). A
// call that reaches a definition is charged what that function exports
// instead.
//
// An argument only computed from a parameter of the caller
// (CallArgument::ForwardsOpaque: `s.p`, `*pp`) exports what the call does
// not decide as Opaque exports of that parameter: the Argument exports of
// the callee become Opaque ones of the caller, so that the helper costs its
// callers what the call inline costs.
//
// Every charge is deduplicated by its key (origin, location, category,
// parameter). The callee is not part of the key, so that a call in a header to
// a function with internal linkage, seen in several translation units, is
// charged once (the callee is then left out if the copies disagree, so the
// result does not depend on the link order). A fallback is keyed by its
// definition, not by its function (but for a function without a
// definition, charged in a file without a location, keyed by the function).
//
// What a report needs to attribute charges to functions and to apply an
// allowlist of trusted functions and classes:
//  - The charges made in code (body obligations, calls, indirect calls)
//    record the contributors whose copies of the code have them (Owners),
//    the union over the copies merged; the fallbacks, the functions defined
//    where they are charged. The charges of calls record their callee: a
//    report trusting it trusts all they charge, what it forwards to other
//    functions included. The charges of calls and the fallbacks also record,
//    for their Bounds, Cast and Union exports, the functions whose own
//    exports they are (Roots), so that trusting those covers them at every
//    level of forwarding calls, not only at the call of the trusted
//    function.
//  - The readable names (and files) the summaries give for those entities
//    (Entities), for reports to match allowlists against.
//  - The functions the link unit defines, charged or not, with the file of
//    their definitions (ChargedEntity::Defined), for reports to tell how many
//    of them are charged something unsafe.
//  - The owner class whose annotation a body charge decided by
//    Mechanism::OwnerInvariant trusts (Trusts), and where it is defined, for
//    reports to list what each such class is credited. Trusting a class no
//    summary locates (UnsafetyScoreEntitySummary::OwnerInvariant) decides
//    nothing: the charge is unsafe.
//  - Likewise, the declaration outside the link unit whose annotation a
//    charge decided by Mechanism::UncheckedAnnotation trusts, named and
//    located by the summaries trusting it (UnsafetyScoreEntitySummary::
//    TrustedDeclarations, the first by path). Such a charge of a call only
//    exists if the call's callee is not known: a call reaching a definition
//    is charged what it exports, and its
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
  /// Body: which report of the lifetime safety analysis the obligation is a
  /// use of, as Obligation::Reported.
  ReportedUse Reported = ReportedUse::None;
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
    return std::tie(Origin, At, Category, By, Reported, Conditional, Trusts,
                    Callee, Param, Counts, LifetimeBy, LifetimeTrusts, EscapeBy,
                    IntoBy, OpaqueBy, Forwards, Owners, Roots) ==
           std::tie(O.Origin, O.At, O.Category, O.By, O.Reported, O.Conditional,
                    O.Trusts, O.Callee, O.Param, O.Counts, O.LifetimeBy,
                    O.LifetimeTrusts, O.EscapeBy, O.IntoBy, O.OpaqueBy,
                    O.Forwards, O.Owners, O.Roots);
  }
};

/// One part of a charge: obligations of one category with one verdict.
struct ChargePart {
  uint64_t Count = 0;
  ObligationCategory Category = ObligationCategory::Null;
  /// What decides them whatever the configuration and if conditional
  /// mechanisms are in force, as Obligation::By and Obligation::Conditional.
  Mechanism By = Mechanism::None;
  llvm::ArrayRef<ConditionalVerdict> Conditional;
  /// For a body charge, which report of the lifetime safety analysis it is a
  /// use of, if any.
  ReportedUse Reported = ReportedUse::None;
};

/// An entity the charges refer to, as its summary names it.
struct ChargedEntity {
  EntityId Id;
  /// The name of a declaration trusted unchecked that is not a contributor
  /// (TrustedDeclaration::Name). Empty for the others, which reports name
  /// from their USRs (nameEntitiesFromUSRs in UnsafetyScoreReport.h).
  std::string Name;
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
  /// those (UnsafetyScoreResult::ListsDefined).
  bool Defined = false;

  bool operator==(const ChargedEntity &O) const {
    return std::tie(Id, Name, File, Internal, OwnerInvariant, TrustedAt,
                    TrustedHolder, Defined) ==
           std::tie(O.Id, O.Name, O.File, O.Internal, O.OwnerInvariant,
                    O.TrustedAt, O.TrustedHolder, O.Defined);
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

  /// Whether Entities has every function the link unit defines (analysis
  /// version 22 and later), so that reports may count them.
  bool ListsDefined = false;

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

  /// Calls \p Fn for each part of \p C that counts in one category with one
  /// verdict. Nothing for an IndirectCall.
  void forEachPart(const ChargedObligation &C,
                   llvm::function_ref<void(const ChargePart &)> Fn) const;

  /// \returns the entity \p Id, if the result names it.
  const ChargedEntity *getEntity(EntityId Id) const;

  bool operator==(const UnsafetyScoreResult &O) const {
    return Files == O.Files && Counts == O.Counts && Owners == O.Owners &&
           Entities == O.Entities && ListsDefined == O.ListsDefined &&
           Charges == O.Charges && SystemRoots == O.SystemRoots &&
           SignedOverflowDefined == O.SignedOverflowDefined &&
           RelaxedAliasing == O.RelaxedAliasing &&
           ExtractionConfigs == O.ExtractionConfigs &&
           Annotations == O.Annotations;
  }
};

} // namespace clang::ssaf

#endif // LLVM_CLANG_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCOREANALYSIS_H
