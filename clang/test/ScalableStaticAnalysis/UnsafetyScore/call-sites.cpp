// An obligation only the callers of a function can guarantee (here, the
// lifetime of what a parameter points to) that only depends on a parameter it
// only reads is exported: the calls of the function, which record what they
// know about their arguments, are charged instead. Whether the parameter is
// null the function checks itself, in its body. The calls name their callee
// by entity id, which the linker rewrites to the id of the callee's own
// summary.

// RUN: rm -rf %t
// RUN: mkdir -p %t
// RUN: split-file %s %t

// RUN: %clang_cc1 -fsyntax-only -I %t %t/tu1.cpp \
// RUN:   --ssaf-extract-summaries=UnsafetyScore \
// RUN:   --ssaf-compilation-unit-id=tu1 \
// RUN:   --ssaf-tu-summary-file=%t/tu1.summary.json
// RUN: %clang_cc1 -fsyntax-only -I %t %t/tu2.cpp \
// RUN:   --ssaf-extract-summaries=UnsafetyScore \
// RUN:   --ssaf-compilation-unit-id=tu2 \
// RUN:   --ssaf-tu-summary-file=%t/tu2.summary.json
// RUN: clang-ssaf-format --encoding --pretty %t/tu2.summary.json -o %t/tu2.summary.pretty.json
// RUN: FileCheck %s --check-prefix=TU2 --input-file=%t/tu2.summary.pretty.json

// The summaries survive a round trip through the JSON format.
// RUN: clang-ssaf-format --type tu %t/tu2.summary.json -o %t/tu2.roundtrip.json
// RUN: diff %t/tu2.summary.json %t/tu2.roundtrip.json

// RUN: clang-ssaf-linker %t/tu1.summary.json %t/tu2.summary.json --pretty -o %t/lu.json
// RUN: FileCheck %s --check-prefix=LU --input-file=%t/lu.json

// The linked summaries, with their rewritten ids, survive a round trip too.
// RUN: clang-ssaf-format --type lu %t/lu.json --pretty -o %t/lu.roundtrip.json
// RUN: diff %t/lu.json %t/lu.roundtrip.json

//--- header.h
int deref(int *p);

//--- tu1.cpp
#include "header.h"
int deref(int *p) { return *p; }

//--- tu2.cpp
#include "header.h"
void helper(int *);
void other() { helper(nullptr); }
int (*pointer)(int *) = deref;
int use(int *q) {
  int x = 0;
  return deref(&x) + deref(q);
}

// In tu2, `deref` is not the first entity.
// TU2:        "callee": {
// TU2-NEXT:   "@": [[TU2_HELPER:[0-9]+]]
// TU2:      "address_taken": [
// TU2-NEXT:   {
// TU2-NEXT:     "@": [[TU2_DEREF:[0-9]+]]
// TU2:      "id": [[TU2_DEREF]],
// TU2-NEXT:   "name": {
// TU2:          "usr": "c:@F@deref#*I#"
// TU2:        "id": [[TU2_HELPER]],
// TU2-NEXT:   "name": {
// TU2:          "usr": "c:@F@helper#*I#"

// The summary of `deref`, from tu1, is the first one after the marker of
// tu1, which records what tu1 records once.
// LU:      "translation_unit": {
// LU:      "entity_id": [[DEREF:[0-9]+]],
// LU-NEXT: "entity_summary": {
// LU-NEXT:   "definition": {
// LU-NEXT:     "column": 5,
// LU-NEXT:     "line": 2,
// LU-NEXT:     "visibility": "external"
// LU-NEXT:   },
// LU-NEXT:   "files": [
// LU-NEXT:     {
// LU-NEXT:       "@": [[TU1:[0-9]+]]
// LU-NEXT:     }
// LU-NEXT:   ],
// LU-NEXT:   "name": "deref",
// LU-NEXT:   "name_file": 0,
// LU-NEXT:   "obligations": [
// LU-NEXT:     {
// LU-NEXT:       "category": "null",
// LU-NEXT:       "column": 28,
// LU-NEXT:       "line": 2
// LU-NEXT:     },
// LU-NEXT:     {
// LU-NEXT:       "by": "exported",
// LU-NEXT:       "category": "lifetime",

// `use` calls it twice: with the address of a local, about which nothing is
// known here (whether it is null decides nothing the callee exports), and
// with its own parameter, to which the obligations are forwarded (the
// argument of the first parameter, "param" 0, omits it). tu2 does
// not define `deref`: it also records what `deref` may do with its argument
// if the link unit did not define it either (it does: tu1): the lifetime,
// bounds and escape of its argument's one level, an entry without categories.
// LU:      "name": "other",
// LU:      "calls": [
// LU-NEXT:   {
// LU-NEXT:     "callee": {
// LU-NEXT:       "@": [[DEREF]]
// LU-NEXT:     },
// LU-NEXT:     "column": 10,
// LU-NEXT:     "if_unresolved": [
// LU-NEXT:       {
// LU-NEXT:         "column": 16,
// LU-NEXT:         "line": 7
// LU-NEXT:       }
// LU-NEXT:     ],
// LU-NEXT:     "line": 7
// LU-NEXT:   },
// LU-NEXT:   {
// LU-NEXT:     "args": [
// LU-NEXT:       {
// LU-NEXT:         "forwards": 0
// LU-NEXT:       }
// LU-NEXT:     ],
// LU-NEXT:     "callee": {
// LU-NEXT:       "@": [[DEREF]]
// LU-NEXT:     },
// LU-NEXT:     "column": 22,

// `pointer` takes its address.
// LU:      "address_taken": [
// LU-NEXT:   {
// LU-NEXT:     "@": [[DEREF]]
// LU-NEXT:   }
// LU-NEXT: ],

// The ids are those of the entities; the file is one too.
// LU:      "id_table": [
// LU:        "id": [[TU1]],
// LU-NEXT:   "name": {
// LU:          "usr": "@ssaf@unsafety-score@file@{{[0-9a-f]+}}"
// LU:        "id": [[DEREF]],
// LU-NEXT:   "name": {
// LU:          "usr": "c:@F@deref#*I#"
