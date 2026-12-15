//===- StaticLibrary.cpp --------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "JSONFormatImpl.h"

#include "clang/ScalableStaticAnalysis/Core/EntityLinker/StaticLibrary.h"
#include "clang/ScalableStaticAnalysis/Core/EntityLinker/TUSummaryEncoding.h"
#include "llvm/TargetParser/Triple.h"

namespace clang::ssaf {

//----------------------------------------------------------------------------
// StaticLibrary
//----------------------------------------------------------------------------

llvm::Expected<StaticLibrary>
JSONFormat::readStaticLibrary(llvm::StringRef Path) {
  // The members are read one at a time from the text.
  Object RootObject;
  RawMembers Raw;
  auto ExpectedBuffer =
      readJSONObject(Path, "StaticLibrary", LibraryRawKeys, RootObject, Raw);
  if (!ExpectedBuffer) {
    return ErrorBuilder::wrap(ExpectedBuffer.takeError())
        .context(ErrorMessages::ReadingFromFile, "StaticLibrary", Path)
        .build();
  }

  if (auto Err = checkSummaryType(RootObject, JSONTypeValueStaticLibrary)) {
    return ErrorBuilder::wrap(std::move(Err))
        .context(ErrorMessages::ReadingFromFile, "StaticLibrary", Path)
        .build();
  }

  auto ExpectedStaticLibrary = readStaticLibraryFromObject(RootObject, Raw);
  if (!ExpectedStaticLibrary) {
    return ErrorBuilder::wrap(ExpectedStaticLibrary.takeError())
        .context(ErrorMessages::ReadingFromFile, "StaticLibrary", Path)
        .build();
  }

  return std::move(*ExpectedStaticLibrary);
}

llvm::Expected<StaticLibrary>
JSONFormat::readStaticLibraryFromObject(const Object &RootObject,
                                        const RawMembers &Raw) {
  auto OptTargetTriple = RootObject.getString("target_triple");
  if (!OptTargetTriple) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "TargetTriple", "target_triple", "string")
        .build();
  }

  if (auto Err = validateNormalizedTargetTriple(*OptTargetTriple)) {
    return ErrorBuilder::wrap(std::move(Err))
        .context(ErrorMessages::ReadingFromField, "TargetTriple",
                 "target_triple")
        .build();
  }

  llvm::Triple T(*OptTargetTriple);

  const Object *NamespaceObject = RootObject.getObject("namespace");
  if (!NamespaceObject) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "BuildNamespace", "namespace", "object")
        .build();
  }

  auto ExpectedNamespace = buildNamespaceFromJSON(*NamespaceObject);
  if (!ExpectedNamespace) {
    return ErrorBuilder::wrap(ExpectedNamespace.takeError())
        .context(ErrorMessages::ReadingFromField, "BuildNamespace", "namespace")
        .build();
  }

  if (getKind(*ExpectedNamespace) != BuildNamespaceKind::StaticLibrary) {
    return ErrorBuilder::create(
               std::errc::invalid_argument,
               ErrorMessages::MismatchedSummaryType,
               buildNamespaceKindToJSON(BuildNamespaceKind::StaticLibrary),
               "namespace.kind",
               buildNamespaceKindToJSON(getKind(*ExpectedNamespace)))
        .build();
  }

  StaticLibrary S(std::move(T), std::move(*ExpectedNamespace));

  std::optional<LazyArray> MembersArray =
      LazyArray::get(RootObject, Raw, "members");
  if (!MembersArray) {
    return ErrorBuilder::create(std::errc::invalid_argument,
                                ErrorMessages::FailedToReadObjectAtField,
                                "StaticLibrary members", "members", "array")
        .build();
  }

  auto &Members = getMembers(S);
  const auto &StaticLibraryTriple = getTargetTriple(S);

  auto MembersErr = MembersArray->forEachObject(
      "StaticLibrary member", SummaryRawKeys,
      [&](size_t Index, const Object &MemberObject,
          const RawMembers &MemberRaw) -> llvm::Error {
        if (auto Err = checkSummaryType(MemberObject, JSONTypeValueTUSummary)) {
          return ErrorBuilder::wrap(std::move(Err))
              .context(ErrorMessages::ReadingFromIndex, "StaticLibrary member",
                       Index)
              .build();
        }

        auto ExpectedMember =
            readTUSummaryEncodingFromObject(MemberObject, MemberRaw);
        if (!ExpectedMember) {
          return ErrorBuilder::wrap(ExpectedMember.takeError())
              .context(ErrorMessages::ReadingFromIndex, "StaticLibrary member",
                       Index)
              .build();
        }

        if (ExpectedMember->getTargetTriple() != StaticLibraryTriple) {
          return ErrorBuilder::create(
                     std::errc::invalid_argument,
                     ErrorMessages::MismatchedSummaryType,
                     llvm::Triple::normalize(StaticLibraryTriple.str()),
                     "target_triple",
                     llvm::Triple::normalize(
                         ExpectedMember->getTargetTriple().str()))
              .context(ErrorMessages::ReadingFromIndex, "StaticLibrary member",
                       Index)
              .build();
        }

        auto MemberNamespace = getTUNamespace(*ExpectedMember);
        auto Owned =
            std::make_unique<TUSummaryEncoding>(std::move(*ExpectedMember));
        auto [It, Inserted] = Members.insert(std::move(Owned));
        if (!Inserted) {
          return ErrorBuilder::create(
                     std::errc::invalid_argument,
                     ErrorMessages::FailedInsertionOnDuplication,
                     "StaticLibrary member", Index, MemberNamespace)
              .build();
        }
        return llvm::Error::success();
      });
  if (MembersErr)
    return std::move(MembersErr);

  return std::move(S);
}

llvm::Error JSONFormat::writeStaticLibrary(const StaticLibrary &S,
                                           llvm::StringRef Path) {
  auto Emit = [&](OStream &J) {
    staticLibraryToJSON(J, S);
    return llvm::Error::success();
  };

  if (auto Error = writeJSON(Path, PrettyPrint, Emit)) {
    return ErrorBuilder::wrap(std::move(Error))
        .context(ErrorMessages::WritingToFile, "StaticLibrary", Path)
        .build();
  }

  return llvm::Error::success();
}

void JSONFormat::staticLibraryToJSON(OStream &J, const StaticLibrary &S) const {
  J.object([&] {
    J.attributeArray("members", [&] {
      for (const auto &Member : getMembers(S)) {
        tuSummaryEncodingToJSON(J, *Member);
      }
    });

    J.attribute("namespace", buildNamespaceToJSON(getNamespace(S)));

    J.attribute("target_triple",
                llvm::Triple::normalize(getTargetTriple(S).str()));

    J.attribute(JSONTypeKey, JSONTypeValueStaticLibrary);
  });
}

} // namespace clang::ssaf
