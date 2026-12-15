//===- UnsafetyScoreCalls.cpp ---------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// What the calls of a translation unit carry, so that the extractor drops
// those that carry nothing.
//
//===----------------------------------------------------------------------===//

#include "UnsafetyScoreCalls.h"
#include "llvm/ADT/DenseMap.h"
#include <bitset>
#include <map>

using namespace clang;
using namespace ssaf;

void ssaf::dropCallsCarryingNothing(
    llvm::ArrayRef<std::pair<EntityId, UnsafetyScoreEntitySummary *>> Summaries,
    llvm::function_ref<bool(EntityId)> IsEmptyDefinition) {
  using Slots = std::bitset<ExportCounts::NumSlots>;
  const Slots All = Slots().set();
  auto Bit = [](ExportCounts::Slot S) { return Slots().set(S); };
  llvm::DenseMap<EntityId, unsigned> IndexOf;
  for (auto [I, Entry] : llvm::enumerate(Summaries))
    IndexOf.try_emplace(Entry.first, I);
  // The summary of the callee of a call that may carry nothing; past the
  // last for a function with an empty summary.
  unsigned Empty = Summaries.size();
  auto CalleeOf = [&](const CallSite &C) -> std::optional<unsigned> {
    if (C.Kind == CallKind::Virtual || C.Kind == CallKind::Indirect ||
        !C.Callee || llvm::any_of(C.Arguments, [](const CallArgument &A) {
          return A.IfUnknown;
        }))
      return std::nullopt;
    auto It = IndexOf.find(*C.Callee);
    if (It == IndexOf.end())
      return IsEmptyDefinition(*C.Callee) ? std::optional<unsigned>(Empty)
                                          : std::nullopt;
    const std::optional<FunctionDefinition> &D =
        Summaries[It->second].second->Definition;
    return D && !D->Virtual ? std::optional<unsigned>(It->second)
                            : std::nullopt;
  };
  // What each function carries for each parameter (ImplicitObjectParam for
  // `this`).
  std::vector<std::map<unsigned, Slots>> Carried(Summaries.size() + 1);
  auto CarriedFor = [&](unsigned Fn, unsigned Param) {
    auto It = Carried[Fn].find(Param);
    return It == Carried[Fn].end() ? Slots() : It->second;
  };
  // A forwarding argument: the caller, its parameter forwarded, the
  // callee's parameter, and how (ExportCounts::getForwardedSlot), by callee.
  struct Forwarding {
    unsigned Caller;
    unsigned From;
    unsigned To;
    bool Opaque;
    bool Mixed;
    bool Also;
  };
  std::vector<llvm::SmallVector<Forwarding, 2>> ForwardingCallers(
      Summaries.size() + 1);
  llvm::SmallVector<unsigned, 16> Worklist;
  auto Carry = [&](unsigned Fn, unsigned Param, Slots S) {
    Slots &Mine = Carried[Fn][Param];
    if ((Mine | S) == Mine)
      return;
    Mine |= S;
    Worklist.push_back(Fn);
  };
  for (auto [I, Entry] : llvm::enumerate(Summaries)) {
    const UnsafetyScoreEntitySummary &S = *Entry.second;
    for (const Obligation &O : S.Obligations) {
      if (O.By != Mechanism::Exported)
        continue;
      std::optional<ExportCounts::Slot> Slot =
          ExportCounts::getSlot(O.Category, O.Export);
      Carry(I, *O.Param, Slot ? Bit(*Slot) : All);
    }
    for (const auto &[Param, Counts] : S.ExportedFor)
      for (unsigned Slot = 0; Slot < ExportCounts::NumSlots; ++Slot)
        if (Counts[ExportCounts::Slot(Slot)])
          Carry(I, Param, Bit(ExportCounts::Slot(Slot)));
    for (const CallSite &C : S.Calls) {
      std::optional<unsigned> Callee = CalleeOf(C);
      for (const CallArgument &A : C.Arguments) {
        if (!A.Forwards)
          continue;
        llvm::SmallVector<unsigned, 2> From{*A.Forwards};
        llvm::append_range(From, A.ForwardsAlso);
        for (auto [J, P] : llvm::enumerate(From)) {
          if (!Callee) {
            Carry(I, P, All);
            continue;
          }
          ForwardingCallers[*Callee].push_back({static_cast<unsigned>(I), P,
                                                A.Param, A.ForwardsOpaque,
                                                A.ForwardsMixed, J != 0});
        }
      }
    }
  }
  // What a forwarding argument brings its caller of what the callee carries,
  // as the whole-program step propagates it, whatever the call decides.
  while (!Worklist.empty()) {
    unsigned Callee = Worklist.pop_back_val();
    for (const Forwarding &F : ForwardingCallers[Callee]) {
      Slots S = CarriedFor(Callee, F.To), Brought;
      for (unsigned Slot = 0; Slot < ExportCounts::NumSlots; ++Slot)
        if (S[Slot])
          if (std::optional<ExportCounts::Slot> Mine =
                  ExportCounts::getForwardedSlot(ExportCounts::Slot(Slot),
                                                 F.From, F.To, F.Opaque,
                                                 F.Mixed, F.Also))
            Brought.set(*Mine);
      if (Brought.any())
        Carry(F.Caller, F.From, Brought);
    }
  }
  for (auto [Id, S] : Summaries)
    llvm::erase_if(S->Calls, [&](CallSite &C) {
      std::optional<unsigned> Callee = CalleeOf(C);
      if (!Callee)
        return false;
      if (llvm::none_of(Carried[*Callee],
                        [](const auto &Entry) { return Entry.second.any(); }))
        return true;
      llvm::erase_if(C.Arguments, [&](CallArgument &A) {
        Slots S = CarriedFor(*Callee, A.Param);
        if (S.none())
          return true;
        if (!S[ExportCounts::EscapeInto])
          A.Into = Mechanism::None;
        // What a forwarding argument decides decides whether the call is
        // charged what the caller's parameter takes (chargeCalls).
        if (A.Forwards)
          return false;
        if (!S[ExportCounts::LifetimeArgument]) {
          A.Lifetime = Mechanism::None;
          A.Conditional.clear();
        }
        if (!S[ExportCounts::EscapeArgument])
          A.Escape = Mechanism::None;
        if (!S[ExportCounts::LifetimeOpaque] && !S[ExportCounts::EscapeOpaque])
          A.Opaque = Mechanism::None;
        return A.Lifetime == Mechanism::None && A.Conditional.empty() &&
               A.Escape == Mechanism::None && A.Opaque == Mechanism::None &&
               A.Into == Mechanism::None;
      });
      return false;
    });
}
