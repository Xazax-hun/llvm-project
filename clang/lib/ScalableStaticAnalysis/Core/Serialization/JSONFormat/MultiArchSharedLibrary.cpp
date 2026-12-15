//===- MultiArchSharedLibrary.cpp -----------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "JSONFormatImpl.h"

#include "clang/ScalableStaticAnalysis/Core/EntityLinker/LUSummaryEncoding.h"
#include "clang/ScalableStaticAnalysis/Core/EntityLinker/MultiArchSharedLibrary.h"
#include "llvm/TargetParser/Triple.h"

namespace clang::ssaf {

//----------------------------------------------------------------------------
// MultiArchSharedLibrary
//----------------------------------------------------------------------------

llvm::Expected<MultiArchSharedLibrary>
JSONFormat::readMultiArchSharedLibrary(llvm::StringRef Path) {
  // The members are read one at a time from the text.
  Object RootObject;
  RawMembers Raw;
  auto ExpectedBuffer = readJSONObject(Path, "MultiArchSharedLibrary",
                                       LibraryRawKeys, RootObject, Raw);
  if (!ExpectedBuffer) {
    return ErrorBuilder::wrap(ExpectedBuffer.takeError())
        .context(ErrorMessages::ReadingFromFile, "MultiArchSharedLibrary", Path)
        .build();
  }

  if (auto Err =
          checkSummaryType(RootObject, JSONTypeValueMultiArchSharedLibrary)) {
    return ErrorBuilder::wrap(std::move(Err))
        .context(ErrorMessages::ReadingFromFile, "MultiArchSharedLibrary", Path)
        .build();
  }

  auto ExpectedM = readMultiArchSharedLibraryFromObject(RootObject, Raw);
  if (!ExpectedM) {
    return ErrorBuilder::wrap(ExpectedM.takeError())
        .context(ErrorMessages::ReadingFromFile, "MultiArchSharedLibrary", Path)
        .build();
  }

  return std::move(*ExpectedM);
}

llvm::Expected<MultiArchSharedLibrary>
JSONFormat::readMultiArchSharedLibraryFromObject(const Object &RootObject,
                                                 const RawMembers &Raw) {
  const Array *NamespaceArray = RootObject.getArray("namespace");
  if (!NamespaceArray) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "NestedBuildNamespace", "namespace", "array")
        .build();
  }

  auto ExpectedNamespace = nestedBuildNamespaceFromJSON(*NamespaceArray);
  if (!ExpectedNamespace) {
    return ErrorBuilder::wrap(ExpectedNamespace.takeError())
        .context(ErrorMessages::ReadingFromField, "NestedBuildNamespace",
                 "namespace")
        .build();
  }

  std::optional<LazyArray> MembersArray =
      LazyArray::get(RootObject, Raw, "members");
  if (!MembersArray) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "MultiArchSharedLibrary members", "members",
                                "array")
        .build();
  }

  MultiArchSharedLibrary M(std::move(*ExpectedNamespace));
  auto &Members = getMembers(M);
  const auto &WrapperNamespace = getNamespace(M);

  auto MembersErr = MembersArray->forEachObject(
      "MultiArchSharedLibrary member", SummaryRawKeys,
      [&](size_t Index, const Object &MemberObject,
          const RawMembers &MemberRaw) -> llvm::Error {
        if (auto Err = checkSummaryType(MemberObject, JSONTypeValueLUSummary)) {
          return ErrorBuilder::wrap(std::move(Err))
              .context(ErrorMessages::ReadingFromIndex,
                       "MultiArchSharedLibrary member", Index)
              .build();
        }

        auto ExpectedMember =
            readLUSummaryEncodingFromObject(MemberObject, MemberRaw);
        if (!ExpectedMember) {
          return ErrorBuilder::wrap(ExpectedMember.takeError())
              .context(ErrorMessages::ReadingFromIndex,
                       "MultiArchSharedLibrary member", Index)
              .build();
        }

        // Every per-arch slice must resolve to the same shared-library
        // identity, so the member's LUNamespace must equal the wrapper's
        // Namespace.
        if (WrapperNamespace != getLUNamespace(*ExpectedMember)) {
          return ErrorBuilder::create(std::errc::invalid_argument,
                                      ErrorMessages::MismatchedNestedNamespace,
                                      "lu_namespace")
              .context(ErrorMessages::ReadingFromIndex,
                       "MultiArchSharedLibrary member", Index)
              .build();
        }

        auto [It, Inserted] = Members.insert(
            std::make_unique<LUSummaryEncoding>(std::move(*ExpectedMember)));
        if (!Inserted) {
          auto MemberTriple =
              llvm::Triple::normalize(getTargetTriple(**It).str());
          return ErrorBuilder::create(
                     std::errc::invalid_argument,
                     ErrorMessages::FailedInsertionOnDuplication,
                     "MultiArchSharedLibrary member", Index, MemberTriple)
              .build();
        }
        return llvm::Error::success();
      });
  if (MembersErr)
    return std::move(MembersErr);

  return std::move(M);
}

llvm::Error
JSONFormat::writeMultiArchSharedLibrary(const MultiArchSharedLibrary &M,
                                        llvm::StringRef Path) {
  auto Emit = [&](OStream &J) {
    J.object([&] {
      J.attributeArray("members", [&] {
        for (const auto &Member : getMembers(M)) {
          luSummaryEncodingToJSON(J, *Member);
        }
      });

      J.attribute("namespace", nestedBuildNamespaceToJSON(getNamespace(M)));

      J.attribute(JSONTypeKey, JSONTypeValueMultiArchSharedLibrary);
    });
    return llvm::Error::success();
  };

  if (auto Error = writeJSON(Path, PrettyPrint, Emit)) {
    return ErrorBuilder::wrap(std::move(Error))
        .context(ErrorMessages::WritingToFile, "MultiArchSharedLibrary", Path)
        .build();
  }

  return llvm::Error::success();
}

} // namespace clang::ssaf
