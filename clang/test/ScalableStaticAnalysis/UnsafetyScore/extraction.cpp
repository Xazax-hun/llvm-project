// RUN: rm -rf %t
// RUN: mkdir -p %t
// RUN: split-file %s %t

// RUN: %clang_cc1 -fsyntax-only -I %t %t/tu1.cpp \
// RUN:   --ssaf-extract-summaries=UnsafetyScore \
// RUN:   --ssaf-compilation-unit-id=tu1 \
// RUN:   --ssaf-tu-summary-file=%t/tu1.summary.json
// RUN: clang-ssaf-format --encoding --pretty %t/tu1.summary.json -o %t/tu1.summary.pretty.json
// RUN: FileCheck %s --input-file=%t/tu1.summary.pretty.json

// The summary survives a round trip through the JSON format.
// RUN: clang-ssaf-format --type tu %t/tu1.summary.json -o %t/tu1.roundtrip.json
// RUN: diff %t/tu1.summary.json %t/tu1.roundtrip.json

// An inline function in a header is summarized in every TU that sees it, and
// the linker keeps one summary for it.
// RUN: %clang_cc1 -fsyntax-only -I %t %t/tu2.cpp \
// RUN:   --ssaf-extract-summaries=UnsafetyScore \
// RUN:   --ssaf-compilation-unit-id=tu2 \
// RUN:   --ssaf-tu-summary-file=%t/tu2.summary.json
// RUN: clang-ssaf-linker %t/tu1.summary.json %t/tu2.summary.json --pretty -o %t/lu.json
// RUN: FileCheck %s --check-prefix=LU --input-file=%t/lu.json
// RUN: FileCheck %s --check-prefix=LU-FILE --input-file=%t/lu.json

// Entities are emitted in the order they are first seen, each file the
// first time a summary refers to it: an entity whose summary has its path.
// A function that refers to one file only has it as the file of its
// definition.
// CHECK:      "entity_id": 0,
// CHECK:      "d": {
// CHECK-NEXT:   "c": 12,
// CHECK-NEXT:   "fi": {
// CHECK-NEXT:     "@": 1
// CHECK:      "ec": [
// CHECK-NEXT:   {
// CHECK-NEXT:     "lifetime": 1,
// CHECK-NEXT:     "p": 0
// CHECK-NEXT:   }
// CHECK-NEXT: ],
// CHECK-NOT:  "fs"
// CHECK:      "c": 41,
// CHECK-NEXT: "k": "null",
// CHECK-NEXT: "l": 1
// CHECK:      "entity_id": 1,
// CHECK-NEXT: "entity_summary": {
// CHECK-NEXT:   "path": "{{.*}}header.h"
// CHECK-NEXT: }
// CHECK:      "entity_id": 2,
// CHECK:      "fi": {
// CHECK-NEXT:   "@": 3
// CHECK:      "c": 29,
// CHECK-NEXT: "k": "overflow",
// CHECK-NEXT: "l": 2
// CHECK:      "entity_id": 3,
// CHECK-NEXT: "entity_summary": {
// CHECK-NEXT:   "path": "{{.*}}tu1.cpp"
// CHECK-NEXT: }
// CHECK:      "entity_id": 4,
// CHECK:      "fi": {
// CHECK-NEXT:   "@": 3
// CHECK:      "by": "known-non-null",
// CHECK-NEXT: "c": 34,
// CHECK-NEXT: "k": "null",
// CHECK-NEXT: "l": 3
// CHECK:      "id": 3,
// CHECK-NEXT: "name": {
// CHECK-NEXT:   "suffix": "",
// CHECK-NEXT:   "usr": "@ssaf@unsafety-score@file@{{[0-9a-f]+}}"
// CHECK:      "id": 1,
// CHECK-NEXT: "name": {
// CHECK-NEXT:   "suffix": "",
// CHECK-NEXT:   "usr": "@ssaf@unsafety-score@file@{{[0-9a-f]+}}"
// CHECK:      "id": 0,
// CHECK-NEXT: "name": {
// CHECK-NEXT:   "suffix": "",
// CHECK-NEXT:   "usr": "c:@F@deref#*1I#"
// CHECK:      "id": 2,
// CHECK-NEXT: "name": {
// CHECK-NEXT:   "suffix": "",
// CHECK-NEXT:   "usr": "c:@F@twice#I#"
// CHECK:      "id": 1,
// CHECK-NEXT: "linkage": {
// CHECK-NEXT:   "type": "External"

// The file both translation units refer to is one entity of the link unit.
// LU-FILE-COUNT-1: "path": "{{.*}}header.h"
// LU-FILE-NOT:     "path": "{{.*}}header.h"

// LU-COUNT-1: "usr": "c:@F@deref#*1I#"
// LU-NOT:     "usr": "c:@F@deref#*1I#"

//--- header.h
inline int deref(const int *p) { return *p; }

//--- tu1.cpp
#include "header.h"
int twice(int x) { return x + x; }
int checked(int *p) { return p ? *p : 0; }

//--- tu2.cpp
#include "header.h"
int use(const int *p) { return deref(p); }
