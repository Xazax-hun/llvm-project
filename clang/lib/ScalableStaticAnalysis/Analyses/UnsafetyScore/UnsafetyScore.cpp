//===- UnsafetyScore.cpp --------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/SHA256.h"
#include <algorithm>
#include <cassert>
#include <map>
#include <tuple>

using namespace clang;
using namespace ssaf;

/// \returns \p Prefix followed by the first 128 bits of the SHA-256 of
/// \p Text, in lowercase hexadecimal.
static std::string hashedUSR(llvm::StringRef Prefix, llvm::StringRef Text) {
  std::array<uint8_t, 32> Hash =
      llvm::SHA256::hash(llvm::arrayRefFromStringRef(Text));
  return (Prefix +
          llvm::toHex(llvm::ArrayRef(Hash).take_front(16), /*LowerCase=*/true))
      .str();
}

std::string ssaf::getFileEntityUSR(llvm::StringRef Path) {
  return hashedUSR(FileEntityUSRPrefix, Path);
}

static constexpr EnumNames<ObligationCategory> CategoryNames[] = {
    {ObligationCategory::Null, "null"},
    {ObligationCategory::Lifetime, "lifetime"},
    {ObligationCategory::Bounds, "bounds"},
    {ObligationCategory::Overflow, "overflow"},
    {ObligationCategory::DivByZero, "div-by-zero"},
    {ObligationCategory::Shift, "shift"},
    {ObligationCategory::Cast, "cast"},
    {ObligationCategory::Conversion, "conversion"},
    {ObligationCategory::Precondition, "precondition"},
    {ObligationCategory::Union, "union"},
    {ObligationCategory::Escape, "escape"}};

static constexpr EnumNames<Verdict> VerdictNames[] = {
    {Verdict::Unsafe, "unsafe"},
    {Verdict::Discharged, "discharged"},
    {Verdict::Trapped, "trapped"},
    {Verdict::Exported, "exported"}};

static constexpr EnumNames<Mechanism> MechanismNames[] = {
    {Mechanism::None, "none"},
    {Mechanism::KnownNonNull, "known-non-null"},
    {Mechanism::ConstantIndex, "constant-index"},
    {Mechanism::Sanitizer, "sanitizer"},
    {Mechanism::Trapv, "trapv"},
    {Mechanism::Hardening, "hardening"},
    {Mechanism::LifetimeSafety, "lifetime-safety"},
    {Mechanism::WebKitRefCounted, "webkit-ref-counted"},
    {Mechanism::WebKitChecked, "webkit-checked"},
    {Mechanism::WebKitRetained, "webkit-retained"},
    {Mechanism::WebKitBorrow, "webkit-borrow"},
    {Mechanism::ObjCArc, "objc-arc"},
    {Mechanism::GcManaged, "gc-managed"},
    {Mechanism::OwnerInvariant, "owner-invariant"},
    {Mechanism::StaticStorage, "static-storage"},
    {Mechanism::OwnStorage, "own-storage"},
    {Mechanism::FreshAllocation, "fresh-allocation"},
    {Mechanism::UncheckedAnnotation, "unchecked-annotation"},
    {Mechanism::Configured, "configured"},
    {Mechanism::ConfiguredTrap, "configured-trap"},
    {Mechanism::Exported, "exported"}};

static constexpr EnumNames<ExportKind> ExportKindNames[] = {
    {ExportKind::Argument, "argument"},
    {ExportKind::Opaque, "opaque"},
    {ExportKind::Into, "into"}};

static constexpr EnumNames<UnknownArgument> UnknownArgumentNames[] = {
    {UnknownArgument::Pointer, "pointer"},
    {UnknownArgument::Object, "object"},
    {UnknownArgument::Reference, "reference"}};

static constexpr EnumNames<ReportedUse> ReportedUseNames[] = {
    {ReportedUse::None, "none"},
    {ReportedUse::Invalidated, "invalidated"},
    {ReportedUse::Dangling, "dangling"}};

static constexpr EnumNames<CallKind> CallKindNames[] = {
    {CallKind::Direct, "direct"},
    {CallKind::Virtual, "virtual"},
    {CallKind::Indirect, "indirect"},
    {CallKind::Message, "message"}};

static constexpr EnumNames<FunctionVisibility> VisibilityNames[] = {
    {FunctionVisibility::Internal, "internal"},
    {FunctionVisibility::Discardable, "discardable"},
    {FunctionVisibility::External, "external"}};

static constexpr EnumNames<SystemRootKind> SystemRootKindNames[] = {
    {SystemRootKind::Sysroot, "sysroot"},
    {SystemRootKind::Builtin, "builtin"},
    {SystemRootKind::ToolchainLibcxx, "toolchain-libcxx"},
    {SystemRootKind::Driver, "driver"},
    {SystemRootKind::Given, "given"}};

static constexpr EnumNames<AnnotationKind> AnnotationKindNames[] = {
    {AnnotationKind::NoEscape, "noescape"},
    {AnnotationKind::LifetimeBound, "lifetimebound"},
    {AnnotationKind::Boundary, "boundary"}};

llvm::StringRef ssaf::toString(ObligationCategory C) {
  return enumName(CategoryNames, C);
}
std::optional<ObligationCategory>
ssaf::categoryFromString(llvm::StringRef Name) {
  return enumFromName(CategoryNames, Name);
}
llvm::StringRef ssaf::toString(Verdict V) { return enumName(VerdictNames, V); }
llvm::StringRef ssaf::toString(Mechanism M) {
  return enumName(MechanismNames, M);
}
std::optional<Mechanism> ssaf::mechanismFromString(llvm::StringRef Name) {
  return enumFromName(MechanismNames, Name);
}
llvm::StringRef ssaf::toString(ExportKind K) {
  return enumName(ExportKindNames, K);
}
std::optional<ExportKind> ssaf::exportKindFromString(llvm::StringRef Name) {
  return enumFromName(ExportKindNames, Name);
}
llvm::StringRef ssaf::toString(UnknownArgument K) {
  return enumName(UnknownArgumentNames, K);
}
std::optional<UnknownArgument>
ssaf::unknownArgumentFromString(llvm::StringRef Name) {
  return enumFromName(UnknownArgumentNames, Name);
}
llvm::StringRef ssaf::toString(ReportedUse R) {
  return enumName(ReportedUseNames, R);
}
llvm::StringRef ssaf::toString(CallKind K) {
  return enumName(CallKindNames, K);
}
std::optional<CallKind> ssaf::callKindFromString(llvm::StringRef Name) {
  return enumFromName(CallKindNames, Name);
}
llvm::StringRef ssaf::toString(FunctionVisibility V) {
  return enumName(VisibilityNames, V);
}
std::optional<FunctionVisibility>
ssaf::visibilityFromString(llvm::StringRef Name) {
  return enumFromName(VisibilityNames, Name);
}
llvm::StringRef ssaf::toString(SystemRootKind K) {
  return enumName(SystemRootKindNames, K);
}
std::optional<SystemRootKind>
ssaf::systemRootKindFromString(llvm::StringRef Name) {
  return enumFromName(SystemRootKindNames, Name);
}
llvm::StringRef ssaf::toString(AnnotationKind K) {
  return enumName(AnnotationKindNames, K);
}
std::optional<AnnotationKind>
ssaf::annotationKindFromString(llvm::StringRef Name) {
  return enumFromName(AnnotationKindNames, Name);
}

bool ssaf::isCallerOnly(ObligationCategory C) {
  switch (C) {
  case ObligationCategory::Lifetime:
  case ObligationCategory::Bounds:
  case ObligationCategory::Cast:
  case ObligationCategory::Union:
  case ObligationCategory::Escape:
    return true;
  case ObligationCategory::Null:
  case ObligationCategory::Overflow:
  case ObligationCategory::DivByZero:
  case ObligationCategory::Shift:
  case ObligationCategory::Conversion:
  case ObligationCategory::Precondition:
    return false;
  }
  llvm_unreachable("unknown ObligationCategory");
}

bool ssaf::isExportedForObject(ObligationCategory C) {
  return C == ObligationCategory::Cast;
}

Verdict ssaf::getVerdict(Mechanism M) {
  switch (M) {
  case Mechanism::None:
    return Verdict::Unsafe;
  case Mechanism::KnownNonNull:
  case Mechanism::ConstantIndex:
  case Mechanism::LifetimeSafety:
  case Mechanism::WebKitRefCounted:
  case Mechanism::WebKitRetained:
  case Mechanism::ObjCArc:
  case Mechanism::GcManaged:
  case Mechanism::OwnerInvariant:
  case Mechanism::StaticStorage:
  case Mechanism::OwnStorage:
  case Mechanism::FreshAllocation:
  case Mechanism::UncheckedAnnotation:
  case Mechanism::Configured:
    return Verdict::Discharged;
  case Mechanism::WebKitChecked:
  case Mechanism::WebKitBorrow:
  case Mechanism::Sanitizer:
  case Mechanism::Trapv:
  case Mechanism::Hardening:
  case Mechanism::ConfiguredTrap:
    return Verdict::Trapped;
  case Mechanism::Exported:
    return Verdict::Exported;
  }
  llvm_unreachable("unknown Mechanism");
}

bool ssaf::trustsAnnotation(Mechanism M) {
  return M == Mechanism::OwnerInvariant || trustsDeclaration(M);
}

bool ssaf::trustsDeclaration(Mechanism M) {
  return M == Mechanism::UncheckedAnnotation || M == Mechanism::Configured ||
         M == Mechanism::ConfiguredTrap;
}

bool ssaf::isConditional(Mechanism M) {
  return llvm::is_contained(ConditionalMechanisms, M);
}

void ssaf::addConditionalVerdict(std::vector<ConditionalVerdict> &Conditional,
                                 Mechanism M) {
  auto It = llvm::lower_bound(
      Conditional, M,
      [](const ConditionalVerdict &C, Mechanism M) { return C.By < M; });
  assert(isConditional(M) && "only conditional mechanisms are recorded");
  assert((It == Conditional.end() || It->By != M) &&
         "a mechanism decides an obligation once");
  Conditional.insert(It, ConditionalVerdict{M});
}

//===----------------------------------------------------------------------===//
// Merging copies
//===----------------------------------------------------------------------===//

/// \returns how favorable a verdict is when copies are merged: the worse copy
/// is the one of lower rank.
unsigned
ssaf::getMergeRank(Mechanism By,
                   const std::vector<ConditionalVerdict> &Conditional) {
  switch (getVerdict(By)) {
  case Verdict::Unsafe:
  case Verdict::Exported:
    return Conditional.empty() ? 0 : 1;
  case Verdict::Trapped:
    return 2;
  case Verdict::Discharged:
    return 3;
  }
  llvm_unreachable("unknown Verdict");
}

void ssaf::mergeVerdict(
    Mechanism &By, std::vector<ConditionalVerdict> &Conditional,
    Mechanism OtherBy,
    const std::vector<ConditionalVerdict> &OtherConditional) {
  unsigned Mine = getMergeRank(By, Conditional);
  unsigned Theirs = getMergeRank(OtherBy, OtherConditional);
  if (Theirs < Mine) {
    By = OtherBy;
    Conditional = OtherConditional;
    return;
  }
  if (Theirs > Mine)
    return;
  if (Mine != 1) {
    By = std::min(By, OtherBy);
    // Only a call argument credited by lifetime safety keeps what
    // conditional mechanisms decide (CallArgument::Conditional).
    if (By != Mechanism::LifetimeSafety) {
      Conditional.clear();
      return;
    }
  }
  std::vector<ConditionalVerdict> Both;
  for (const ConditionalVerdict &C : Conditional) {
    auto It = llvm::find_if(OtherConditional, [&](const ConditionalVerdict &O) {
      return O.By == C.By;
    });
    if (It != OtherConditional.end())
      Both.push_back(C);
  }
  Conditional = std::move(Both);
}

ObligationCategory ExportCounts::getCategory(Slot S) {
  switch (S) {
  case LifetimeArgument:
  case LifetimeOpaque:
    return ObligationCategory::Lifetime;
  case Bounds:
    return ObligationCategory::Bounds;
  case Cast:
    return ObligationCategory::Cast;
  case Union:
    return ObligationCategory::Union;
  case EscapeArgument:
  case EscapeOpaque:
  case EscapeInto:
    return ObligationCategory::Escape;
  case NumSlots:
    break;
  }
  llvm_unreachable("unknown Slot");
}

std::optional<ExportCounts::Slot> ExportCounts::getSlot(ObligationCategory C,
                                                        ExportKind K) {
  bool Argument = K == ExportKind::Argument;
  if (K == ExportKind::Into)
    return C == ObligationCategory::Escape ? std::optional(EscapeInto)
                                           : std::nullopt;
  switch (C) {
  case ObligationCategory::Lifetime:
    return Argument ? LifetimeArgument : LifetimeOpaque;
  case ObligationCategory::Bounds:
    return Bounds;
  case ObligationCategory::Cast:
    return Cast;
  case ObligationCategory::Union:
    return Union;
  case ObligationCategory::Escape:
    return Argument ? EscapeArgument : EscapeOpaque;
  default:
    return std::nullopt;
  }
}

static constexpr EnumNames<ExportCounts::Slot> SlotNames[] = {
    {ExportCounts::LifetimeArgument, "lifetime"},
    {ExportCounts::LifetimeOpaque, "lifetime-opaque"},
    {ExportCounts::Bounds, "bounds"},
    {ExportCounts::Cast, "cast"},
    {ExportCounts::Union, "union"},
    {ExportCounts::EscapeArgument, "escape"},
    {ExportCounts::EscapeOpaque, "escape-opaque"},
    {ExportCounts::EscapeInto, "escape-into"}};

llvm::StringRef ExportCounts::getName(Slot S) { return enumName(SlotNames, S); }

std::optional<ExportCounts::Slot>
ExportCounts::slotFromName(llvm::StringRef Name) {
  return enumFromName(SlotNames, Name);
}

bool ExportCounts::isForObject(Slot S) {
  return S == EscapeInto || isExportedForObject(getCategory(S));
}

std::optional<ExportCounts::Slot>
ExportCounts::getForwardedSlot(Slot S, unsigned From, unsigned To, bool Opaque,
                               bool Also) {
  if (From == ImplicitObjectParam) {
    bool Whole = !Opaque && !Also;
    // The accesses of a view through the whole object, as its accessors
    // export them (`(*this)[i]` in `at(i)`).
    if (S == EscapeInto || (Whole && isForObject(S)) ||
        (Whole && S == LifetimeOpaque && To == ImplicitObjectParam))
      return S;
    return std::nullopt;
  }
  if (Also && (S == Bounds || S == Cast || S == Union))
    return std::nullopt;
  if (Opaque && S == LifetimeArgument)
    S = LifetimeOpaque;
  else if (Opaque && (S == EscapeArgument || S == EscapeInto))
    S = EscapeOpaque;
  return S;
}

std::optional<EntityId>
ssaf::mergeTrusts(Mechanism By, Mechanism IntoBy, std::optional<EntityId> Into,
                  Mechanism FromBy, std::optional<EntityId> From,
                  llvm::function_ref<bool(EntityId, EntityId)> Less) {
  if (!trustsAnnotation(By))
    return std::nullopt;
  if (IntoBy != By)
    Into = std::nullopt;
  if (FromBy != By)
    From = std::nullopt;
  if (!Into || !From)
    return Into ? Into : From;
  if (Less)
    return Less(*From, *Into) ? From : Into;
  return std::min(*Into, *From);
}

namespace {
/// Rewrites the file indices of summaries into those of a merged file list,
/// sorted by entity (the paths are in the summaries of the files).
struct FileMerger {
  std::vector<EntityId> Files;
  std::vector<unsigned> IntoMap, FromMap;

  FileMerger(const std::vector<EntityId> &Into,
             const std::vector<EntityId> &From) {
    std::map<EntityId, unsigned> Ids;
    for (EntityId F : Into)
      Ids.try_emplace(F, 0);
    for (EntityId F : From)
      Ids.try_emplace(F, 0);
    for (auto &[Id, Index] : Ids) {
      Index = Files.size();
      Files.push_back(Id);
    }
    for (EntityId F : Into)
      IntoMap.push_back(Ids.at(F));
    for (EntityId F : From)
      FromMap.push_back(Ids.at(F));
  }
};

/// \returns the location \p L and its candidates in other files
/// \p Elsewhere, their files rewritten with \p Map if it is not null.
std::vector<DeclarationLocation>
candidates(const DeclarationLocation &L,
           const std::vector<DeclarationLocation> &Elsewhere,
           const std::vector<unsigned> *Map) {
  std::vector<DeclarationLocation> Result{L};
  llvm::append_range(Result, Elsewhere);
  if (Map)
    for (DeclarationLocation &C : Result)
      C.File = (*Map)[C.File];
  return Result;
}

/// Keeps of \p Candidates the first in each file, by line, column and
/// expansion: that in the first file (by entity) as \p L, the others as
/// \p Elsewhere, sorted. Which file is first is up to the whole-program
/// step, which knows the paths.
void setCandidates(DeclarationLocation &L,
                   std::vector<DeclarationLocation> &Elsewhere,
                   std::vector<DeclarationLocation> Candidates) {
  assert(!Candidates.empty() && "no location");
  llvm::sort(Candidates);
  Candidates.erase(llvm::unique(Candidates,
                                [](const DeclarationLocation &A,
                                   const DeclarationLocation &B) {
                                  return A.File == B.File;
                                }),
                   Candidates.end());
  L = Candidates.front();
  Elsewhere.assign(std::next(Candidates.begin()), Candidates.end());
}

auto obligationKey(const Obligation &O) {
  return std::make_tuple(O.File, O.Line, O.Column, O.Expansion, O.Ordinal,
                         O.Category);
}

/// The callee is part of the key: copies of a call of a function with
/// internal linkage call different entities, which stay separate calls so
/// that the result does not depend on which is linked first.
auto callKey(const CallSite &C) {
  return std::make_tuple(C.File, C.Line, C.Column, C.Expansion, C.Ordinal,
                         C.Callee);
}

void mergeObligation(Obligation &Into, const Obligation &From) {
  bool IntoExported = Into.By == Mechanism::Exported;
  bool FromExported = From.By == Mechanism::Exported;
  Mechanism IntoBy = Into.By;
  mergeVerdict(Into.By, Into.Conditional, From.By, From.Conditional);
  Into.Trusts = mergeTrusts(Into.By, IntoBy, Into.Trusts, From.By, From.Trusts);
  if (Into.By != Mechanism::Exported) {
    Into.Export = ExportKind::Argument;
    Into.Param = std::nullopt;
    return;
  }
  // The exported copy is the worse: it is how the obligation is exported.
  if (!IntoExported) {
    Into.Export = From.Export;
    Into.Param = From.Param;
    return;
  }
  if (!FromExported || (Into.Param == From.Param && Into.Export == From.Export))
    return;
  // Otherwise Opaque, of the lower of the parameters the copies depend on.
  Into.Param = std::min(*Into.Param, *From.Param);
  Into.Export = ExportKind::Opaque;
}

void mergeArgument(CallArgument &Into, const CallArgument *From) {
  static const CallArgument Unknown{0};
  const CallArgument &Other = From ? *From : Unknown;
  std::vector<ConditionalVerdict> None;
  Mechanism IntoLifetime = Into.Lifetime;
  mergeVerdict(Into.Lifetime, Into.Conditional, Other.Lifetime,
               Other.Conditional);
  Into.Owner = mergeTrusts(Into.Lifetime, IntoLifetime, Into.Owner,
                           Other.Lifetime, Other.Owner);
  mergeVerdict(Into.Escape, None, Other.Escape, {});
  mergeVerdict(Into.Opaque, None, Other.Opaque, {});
  mergeVerdict(Into.Into, None, Other.Into, {});
  if (Into.Forwards != Other.Forwards ||
      Into.ForwardsAlso != Other.ForwardsAlso)
    Into.Forwards = std::nullopt;
  Into.ForwardsOpaque =
      Into.Forwards && (Into.ForwardsOpaque || Other.ForwardsOpaque);
  Into.ForwardsLocal =
      Into.Forwards && (Into.ForwardsLocal || Other.ForwardsLocal);
  Into.ForwardsView =
      Into.Forwards && (Into.ForwardsView || Other.ForwardsView);
  if (!Into.Forwards)
    Into.ForwardsAlso.clear();
  // What a copy that does not see the callee's definition records of what
  // the argument passes is kept (a copy that sees it records nothing): the
  // more severe (a pointer, charged more than a reference), for a
  // deterministic merge.
  if (Other.IfUnknown &&
      (!Into.IfUnknown || *Other.IfUnknown < *Into.IfUnknown))
    Into.IfUnknown = Other.IfUnknown;
  if (Into.NoEscape != Other.NoEscape)
    Into.NoEscape = std::nullopt;
}

bool knowsNothing(const CallArgument &A) {
  return A.Lifetime == Mechanism::None && A.Conditional.empty() &&
         A.Escape == Mechanism::None && A.Opaque == Mechanism::None &&
         A.Into == Mechanism::None && !A.Forwards && !A.IfUnknown;
}

void mergeCall(CallSite &Into, const CallSite &From) {
  // A copy that knows the callee less (a virtual call, an indirect one
  // still less, as CallKind orders them) is the worse.
  Into.Kind = std::max(Into.Kind, From.Kind);
  // Both are sorted by parameter; an argument only one copy knows something
  // about is merged with nothing known.
  std::vector<CallArgument> Merged;
  auto I = Into.Arguments.begin(), IE = Into.Arguments.end();
  auto F = From.Arguments.begin(), FE = From.Arguments.end();
  while (I != IE || F != FE) {
    CallArgument A{0};
    if (F == FE || (I != IE && I->Param < F->Param)) {
      A = *I++;
      mergeArgument(A, nullptr);
    } else if (I == IE || F->Param < I->Param) {
      A = *F++;
      mergeArgument(A, nullptr);
    } else {
      A = *I++;
      mergeArgument(A, &*F++);
    }
    if (!knowsNothing(A))
      Merged.push_back(std::move(A));
  }
  Into.Arguments = std::move(Merged);
}
} // namespace

void ssaf::mergeSummaries(UnsafetyScoreEntitySummary &Into,
                          const UnsafetyScoreEntitySummary &From) {
  // The entity of a file is named by the hash of its path: two paths are two
  // files whose hashes collide, which the link unit cannot tell apart.
  if (Into.FilePath != From.FilePath)
    llvm::reportFatalUsageError(
        llvm::Twine("UnsafetyScore: one file entity has the paths '") +
        Into.FilePath.value_or("") + "' and '" + From.FilePath.value_or("") +
        "' (a hash collision)");
  FileMerger Files(Into.Files, From.Files);

  std::map<decltype(obligationKey(std::declval<Obligation>())), Obligation>
      Obligations;
  for (Obligation O : Into.Obligations) {
    O.File = Files.IntoMap[O.File];
    Obligations.emplace(obligationKey(O), std::move(O));
  }
  for (Obligation O : From.Obligations) {
    O.File = Files.FromMap[O.File];
    auto [It, Inserted] = Obligations.try_emplace(obligationKey(O), O);
    if (!Inserted)
      mergeObligation(It->second, O);
  }

  std::map<decltype(callKey(std::declval<CallSite>())), CallSite> Calls;
  for (CallSite C : Into.Calls) {
    C.File = Files.IntoMap[C.File];
    // The parts of an implicit copy may call one constructor at one key.
    auto [It, Inserted] = Calls.try_emplace(callKey(C), C);
    if (!Inserted)
      mergeCall(It->second, C);
  }
  for (CallSite C : From.Calls) {
    C.File = Files.FromMap[C.File];
    auto [It, Inserted] = Calls.try_emplace(callKey(C), C);
    if (!Inserted)
      mergeCall(It->second, C);
  }

  if (Into.Definition) {
    FunctionDefinition &I = *Into.Definition;
    DeclarationLocation L;
    setCandidates(L, I.Elsewhere,
                  candidates(I.getLocation(), I.Elsewhere, &Files.IntoMap));
    I.setLocation(L);
  }
  if (From.Definition) {
    const FunctionDefinition &D = *From.Definition;
    std::vector<DeclarationLocation> Locations =
        candidates(D.getLocation(), D.Elsewhere, &Files.FromMap);
    if (Into.Definition) {
      const FunctionDefinition &I = *Into.Definition;
      llvm::append_range(Locations,
                         candidates(I.getLocation(), I.Elsewhere, nullptr));
    } else {
      Into.Definition = D;
      Into.Definition->Annotations.clear();
    }
    FunctionDefinition &I = *Into.Definition;
    DeclarationLocation L;
    setCandidates(L, I.Elsewhere, std::move(Locations));
    I.setLocation(L);
    I.Vis = std::max(I.Vis, D.Vis);
    I.Virtual |= D.Virtual;
    I.NonNullReturn |= D.NonNullReturn;
    // But the analysis vouches for it only where every copy is analyzed, so
    // that enabling it in one translation unit only credits nothing more.
    I.LifetimeVouched &= D.LifetimeVouched;
    // The copies of a definition are the same code: an annotation any of
    // them trusts is trusted.
    std::vector<CheckedAnnotation> Annotations;
    auto II = I.Annotations.begin(), IE = I.Annotations.end();
    auto DI = D.Annotations.begin(), DE = D.Annotations.end();
    while (II != IE || DI != DE) {
      if (DI == DE || (II != IE && II->key() < DI->key())) {
        Annotations.push_back(*II++);
        continue;
      }
      CheckedAnnotation A = *DI++;
      if (II != IE && II->key() == A.key()) {
        const CheckedAnnotation &B = *II++;
        if (B.Trusted != A.Trusted ? B.Trusted
                                   : std::tie(B.Reason, B.ParamName) <
                                         std::tie(A.Reason, A.ParamName))
          A = B;
      }
      Annotations.push_back(std::move(A));
    }
    I.Annotations = std::move(Annotations);
  }

  // The copies of a definition are the same code, which exports the same
  // obligations: of copies that differ, the union, so that the result does
  // not depend on the order of the merges.
  for (const auto &[Param, Row] : From.ExportedFor)
    Into.ExportedFor[Param].add(Row);
  Into.Internal |= From.Internal;
  // TranslationUnit is that of a marker entity, which has internal linkage:
  // each translation unit's is its own, never merged. FilePath is the same
  // (checked above).

  Into.Files = std::move(Files.Files);
  Into.Obligations.clear();
  for (auto &[Key, O] : Obligations)
    Into.Obligations.push_back(std::move(O));
  Into.Calls.clear();
  for (auto &[Key, C] : Calls)
    Into.Calls.push_back(std::move(C));
  Into.AddressTaken.insert(Into.AddressTaken.end(), From.AddressTaken.begin(),
                           From.AddressTaken.end());
  llvm::sort(Into.AddressTaken);
  Into.AddressTaken.erase(llvm::unique(Into.AddressTaken),
                          Into.AddressTaken.end());
  for (TrustedDeclaration &D : Into.TrustedDeclarations)
    D.At.File = Files.IntoMap[D.At.File];
  for (TrustedDeclaration D : From.TrustedDeclarations) {
    D.At.File = Files.FromMap[D.At.File];
    Into.TrustedDeclarations.push_back(std::move(D));
  }
  llvm::sort(Into.TrustedDeclarations);
  Into.TrustedDeclarations.erase(llvm::unique(Into.TrustedDeclarations),
                                 Into.TrustedDeclarations.end());
  // Where the class is defined, the same in every copy (the first in each
  // file if not).
  std::vector<DeclarationLocation> Owners;
  if (Into.OwnerInvariant)
    Owners = candidates(*Into.OwnerInvariant, Into.OwnerInvariantElsewhere,
                        &Files.IntoMap);
  if (From.OwnerInvariant)
    llvm::append_range(Owners, candidates(*From.OwnerInvariant,
                                          From.OwnerInvariantElsewhere,
                                          &Files.FromMap));
  if (!Owners.empty()) {
    Into.OwnerInvariant.emplace();
    setCandidates(*Into.OwnerInvariant, Into.OwnerInvariantElsewhere,
                  std::move(Owners));
  }
}
