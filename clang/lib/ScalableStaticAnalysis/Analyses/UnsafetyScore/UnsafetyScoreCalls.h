//===- UnsafetyScoreCalls.h -------------------------------------*- C++ -*-===//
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

#ifndef LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORECALLS_H
#define LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORECALLS_H

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScore.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"

namespace clang {

namespace ssaf {

/// Drops what the calls of the functions the translation unit defines (not
/// virtual ones) carry for nothing. A function carries an exported slot
/// (ExportCounts::Slot) for a parameter if it exports an obligation of that
/// slot for it, or forwards it to a call that carries something for the
/// parameter it initializes, transitively (all slots for a call of a
/// function not defined here, a virtual or an indirect one). A call of a
/// function that carries nothing is dropped; an argument for a parameter it
/// carries nothing for too; what an argument knows about the Into exports
/// is dropped when the callee carries none, and, for an argument forwarding
/// nothing, about the Lifetime Argument and Escape Argument exports, and the
/// argument too if it is left knowing nothing. Such
/// a call or argument decides and forwards nothing that the whole-program
/// step charges, and the definition is the same in every translation unit.
/// (A function that only such calls reach is found dead rather than called,
/// which charges it nothing either.)
/// \p Summaries are those of the translation unit, by entity;
/// \p IsEmptyDefinition tells the functions it defines whose summary is
/// empty, and so not kept.
void dropCallsCarryingNothing(
    llvm::ArrayRef<std::pair<EntityId, UnsafetyScoreEntitySummary *>> Summaries,
    llvm::function_ref<bool(EntityId)> IsEmptyDefinition);

} // namespace ssaf
} // namespace clang

#endif // LLVM_CLANG_LIB_SCALABLESTATICANALYSIS_ANALYSES_UNSAFETYSCORE_UNSAFETYSCORECALLS_H
