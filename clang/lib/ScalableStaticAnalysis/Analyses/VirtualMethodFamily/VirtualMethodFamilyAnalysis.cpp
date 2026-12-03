//===- VirtualMethodFamilyAnalysis.cpp ------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/VirtualMethodFamily/VirtualMethodFamily.h"
#include "clang/ScalableStaticAnalysis/Core/Model/EntityId.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/AnalysisRegistry.h"
#include "clang/ScalableStaticAnalysis/Core/WholeProgramAnalysis/SummaryAnalysis.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/raw_ostream.h"
#include <cassert>
#include <map>
#include <optional>
#include <utility>

using namespace clang::ssaf;

namespace {

struct MethodFamilyUnionFind {
  EntityId find(EntityId E);
  void unionSets(EntityId A, EntityId B);

  auto keys() const { return llvm::make_first_range(Roots); }

private:
  llvm::DenseMap<EntityId, EntityId> Roots;
};

class VirtualMethodFamilyAnalysis final
    : public SummaryAnalysis<VirtualMethodFamilyAnalysisResult,
                             VirtualMethodSummary> {
public:
  llvm::Error add(EntityId Id, const VirtualMethodSummary &Summary) override {
    Data[Id] = &Summary;
    return llvm::Error::success();
  }

  llvm::Error finalize() override;

private:
  /// Fill the \c Family map.
  void groupParamsAndReturnEntities();

  /// Make the param and return IDs share a family.
  void unionParamsAndReturnEntitiesInSummaries(const VirtualMethodSummary &LHS,
                                               const VirtualMethodSummary &RHS);

  MethodFamilyUnionFind Family;
  /// The override families of the methods themselves.
  MethodFamilyUnionFind Methods;
  std::map<EntityId, const VirtualMethodSummary *> Data;
};
} // namespace

EntityId MethodFamilyUnionFind::find(EntityId E) {
  auto It = Roots.find(E);
  if (It == Roots.end()) {
    Roots.try_emplace(E, E); // Self-rooted singleton.
    return E;
  }
  if (It->second == E)
    return E;
  EntityId Root = find(It->second);
  Roots.insert_or_assign(E, Root); // Path compression.
  return Root;
}

void MethodFamilyUnionFind::unionSets(EntityId A, EntityId B) {
  EntityId RootA = find(A);
  EntityId RootB = find(B);
  if (RootA == RootB)
    return;

  // Prefer the lexicographically-smaller rep for stable output across runs.
  if (RootB < RootA)
    std::swap(RootA, RootB);

  Roots.insert_or_assign(RootB, RootA);
}

void VirtualMethodFamilyAnalysis::unionParamsAndReturnEntitiesInSummaries(
    const VirtualMethodSummary &LHS, const VirtualMethodSummary &RHS) {
  assert(LHS.ParamEntities.size() == RHS.ParamEntities.size());
  assert(LHS.ReturnEntity.has_value() == RHS.ReturnEntity.has_value());

  using llvm::zip_equal;
  for (auto [LParam, RParam] : zip_equal(LHS.ParamEntities, RHS.ParamEntities))
    Family.unionSets(LParam, RParam);

  if (LHS.ReturnEntity.has_value())
    Family.unionSets(*LHS.ReturnEntity, *RHS.ReturnEntity);
}

void VirtualMethodFamilyAnalysis::groupParamsAndReturnEntities() {
  for (const auto &[Method, CurrSum] : Data) {
    Methods.find(Method);
    for (EntityId OverriddenMethodId : CurrSum->OverriddenMethods) {
      Methods.unionSets(Method, OverriddenMethodId);
      // The overridden method has no summary e.g. when it is implicit or one
      // of its parameters has no entity.
      auto BaseSumIt = Data.find(OverriddenMethodId);
      if (BaseSumIt != Data.end())
        unionParamsAndReturnEntitiesInSummaries(*CurrSum, *BaseSumIt->second);
    }
  }
}

llvm::Error VirtualMethodFamilyAnalysis::finalize() {
  groupParamsAndReturnEntities();

  auto &R = getResult();
  for (EntityId E : Family.keys())
    R.RetAndParamData.insert({E, Family.find(E)});
  for (EntityId M : Methods.keys())
    R.MethodFamilies.insert({M, Methods.find(M)});
  return llvm::Error::success();
}

static AnalysisRegistry::Add<VirtualMethodFamilyAnalysis>
    RegisterAnalysis("Override-family equivalence classes for virtual methods");

//===----------------------------------------------------------------------===//
// Printing
//===----------------------------------------------------------------------===//

static void printEntityIds(llvm::raw_ostream &OS,
                           llvm::ArrayRef<EntityId> Ids) {
  OS << "[";
  llvm::interleaveComma(Ids, OS, [&](EntityId Id) { OS << Id; });
  OS << "]";
}

namespace clang::ssaf {

llvm::raw_ostream &operator<<(llvm::raw_ostream &OS,
                              const VirtualMethodSummary &S) {
  OS << "VirtualMethodSummary { params=";
  printEntityIds(OS, S.ParamEntities);
  OS << ", return=";
  if (S.ReturnEntity)
    OS << *S.ReturnEntity;
  else
    OS << "<none>";
  OS << ", overridden=";
  printEntityIds(OS, S.OverriddenMethods);
  return OS << " }";
}

llvm::raw_ostream &operator<<(llvm::raw_ostream &OS,
                              const VirtualMethodFamilyAnalysisResult &R) {
  OS << "VirtualMethodFamilyAnalysisResult with " << R.RetAndParamData.size()
     << " entries ";
  // DenseMap iteration order depends on hashing, so sort for stable output.
  auto PrintSorted = [&OS](const llvm::DenseMap<EntityId, EntityId> &Map) {
    if (Map.empty()) {
      OS << "{}";
      return;
    }
    llvm::SmallVector<std::pair<EntityId, EntityId>> Entries(Map.begin(),
                                                             Map.end());
    llvm::sort(Entries, llvm::less_first());
    OS << "{\n";
    for (const auto &[Id, FamilyId] : Entries)
      OS << "  " << Id << " -> " << FamilyId << "\n";
    OS << "}";
  };
  PrintSorted(R.RetAndParamData);
  if (R.MethodFamilies.empty())
    return OS;
  OS << " methods ";
  PrintSorted(R.MethodFamilies);
  return OS;
}

// NOLINTNEXTLINE(misc-use-internal-linkage)
volatile int VirtualMethodFamilyAnalysisAnchorSource = 0;
} // namespace clang::ssaf
