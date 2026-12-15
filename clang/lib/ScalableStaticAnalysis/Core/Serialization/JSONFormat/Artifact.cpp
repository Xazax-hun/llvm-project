//===- Artifact.cpp -------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Generic artifact read/write entry points that dispatch on the
// self-describing "type" field of the JSON document.
//
//===----------------------------------------------------------------------===//

#include "JSONFormatImpl.h"

namespace clang::ssaf {

/// The members that the readers of each artifact keep as text.
static constexpr llvm::StringRef SummaryRawKeys[] = {"data", "id_table",
                                                     "linkage_table"};
static constexpr llvm::StringRef WPASuiteRawKeys[] = {"id_table", "results"};

llvm::Expected<Artifact> JSONFormat::readArtifact(llvm::StringRef Path) {
  // As the readers of each artifact, the large members are read one entry at
  // a time from the text. Those the artifact does not read are checked.
  Object RootObject;
  RawMembers Raw;
  auto ExpectedBuffer = readJSONObject(
      Path, "Artifact", {"data", "id_table", "linkage_table", "results"},
      RootObject, Raw);
  if (!ExpectedBuffer) {
    return ErrorBuilder::wrap(ExpectedBuffer.takeError())
        .context(ErrorMessages::ReadingFromFile, "Artifact", Path)
        .build();
  }
  auto ExpectedType = readSummaryType(RootObject);
  if (!ExpectedType) {
    return ErrorBuilder::wrap(ExpectedType.takeError())
        .context(ErrorMessages::ReadingFromFile, "Artifact", Path)
        .build();
  }
  llvm::ArrayRef<llvm::StringRef> Read = SummaryRawKeys;
  if (*ExpectedType == JSONTypeValueWPASuite)
    Read = WPASuiteRawKeys;
  if (auto Err = checkUnreadMembers(Raw, Read)) {
    return ErrorBuilder::wrap(std::move(Err))
        .context(ErrorMessages::ReadingFromFile, "Artifact", Path)
        .build();
  }

  // Dispatch by the self-describing type field. The helpers operate on
  // the already-split root object so the file is read only once per
  // readArtifact call.
  if (*ExpectedType == JSONTypeValueTUSummary) {
    auto ExpectedTU = readTUSummaryFromObject(RootObject, Raw);
    if (!ExpectedTU) {
      return ErrorBuilder::wrap(ExpectedTU.takeError())
          .context(ErrorMessages::ReadingFromFile, "Artifact", Path)
          .build();
    }
    return Artifact{std::move(*ExpectedTU)};
  }

  if (*ExpectedType == JSONTypeValueLUSummary) {
    auto ExpectedLU = readLUSummaryFromObject(RootObject, Raw);
    if (!ExpectedLU) {
      return ErrorBuilder::wrap(ExpectedLU.takeError())
          .context(ErrorMessages::ReadingFromFile, "Artifact", Path)
          .build();
    }
    return Artifact{std::move(*ExpectedLU)};
  }

  if (*ExpectedType == JSONTypeValueWPASuite) {
    auto ExpectedWPA = readWPASuiteFromObject(RootObject, Raw);
    if (!ExpectedWPA) {
      return ErrorBuilder::wrap(ExpectedWPA.takeError())
          .context(ErrorMessages::ReadingFromFile, "Artifact", Path)
          .build();
    }
    return Artifact{std::move(*ExpectedWPA)};
  }

  return ErrorBuilder::create(std::errc::invalid_argument,
                              ErrorMessages::UnknownArtifactType, *ExpectedType,
                              JSONTypeKey, JSONTypeValueTUSummary,
                              JSONTypeValueLUSummary, JSONTypeValueWPASuite)
      .context(ErrorMessages::ReadingFromFile, "Artifact", Path)
      .build();
}

llvm::Error JSONFormat::writeArtifact(const Artifact &A, llvm::StringRef Path) {
  return std::visit(
      [&](const auto &S) -> llvm::Error {
        using T = std::decay_t<decltype(S)>;
        if constexpr (std::is_same_v<T, TUSummary>) {
          return writeTUSummary(S, Path);
        } else if constexpr (std::is_same_v<T, LUSummary>) {
          return writeLUSummary(S, Path);
        } else {
          static_assert(std::is_same_v<T, WPASuite>,
                        "Artifact visitor must cover all variant alternatives");
          return writeWPASuite(S, Path);
        }
      },
      A);
}

llvm::Expected<ArtifactEncoding>
JSONFormat::readArtifactEncoding(llvm::StringRef Path) {
  // As in readArtifact.
  Object RootObject;
  RawMembers Raw;
  auto ExpectedBuffer =
      readJSONObject(Path, "ArtifactEncoding", SummaryRawKeys, RootObject, Raw);
  if (!ExpectedBuffer) {
    return ErrorBuilder::wrap(ExpectedBuffer.takeError())
        .context(ErrorMessages::ReadingFromFile, "ArtifactEncoding", Path)
        .build();
  }

  auto ExpectedType = readSummaryType(RootObject);
  if (!ExpectedType) {
    return ErrorBuilder::wrap(ExpectedType.takeError())
        .context(ErrorMessages::ReadingFromFile, "ArtifactEncoding", Path)
        .build();
  }
  llvm::ArrayRef<llvm::StringRef> Read;
  if (*ExpectedType == JSONTypeValueTUSummary ||
      *ExpectedType == JSONTypeValueLUSummary)
    Read = SummaryRawKeys;
  if (auto Err = checkUnreadMembers(Raw, Read)) {
    return ErrorBuilder::wrap(std::move(Err))
        .context(ErrorMessages::ReadingFromFile, "ArtifactEncoding", Path)
        .build();
  }

  // Dispatch by the self-describing type field. The helpers operate on
  // the already-split root object so the file is read only once per
  // readArtifactEncoding call.
  if (*ExpectedType == JSONTypeValueTUSummary) {
    auto ExpectedTU = readTUSummaryEncodingFromObject(RootObject, Raw);
    if (!ExpectedTU) {
      return ErrorBuilder::wrap(ExpectedTU.takeError())
          .context(ErrorMessages::ReadingFromFile, "ArtifactEncoding", Path)
          .build();
    }
    return ArtifactEncoding{std::move(*ExpectedTU)};
  }

  if (*ExpectedType == JSONTypeValueLUSummary) {
    auto ExpectedLU = readLUSummaryEncodingFromObject(RootObject, Raw);
    if (!ExpectedLU) {
      return ErrorBuilder::wrap(ExpectedLU.takeError())
          .context(ErrorMessages::ReadingFromFile, "ArtifactEncoding", Path)
          .build();
    }
    return ArtifactEncoding{std::move(*ExpectedLU)};
  }

  if (*ExpectedType == JSONTypeValueStaticLibrary) {
    auto ExpectedStaticLibrary = readStaticLibraryFromObject(RootObject);
    if (!ExpectedStaticLibrary) {
      return ErrorBuilder::wrap(ExpectedStaticLibrary.takeError())
          .context(ErrorMessages::ReadingFromFile, "ArtifactEncoding", Path)
          .build();
    }
    return ArtifactEncoding{std::move(*ExpectedStaticLibrary)};
  }

  if (*ExpectedType == JSONTypeValueMultiArchStaticLibrary) {
    auto ExpectedM = readMultiArchStaticLibraryFromObject(RootObject);
    if (!ExpectedM) {
      return ErrorBuilder::wrap(ExpectedM.takeError())
          .context(ErrorMessages::ReadingFromFile, "ArtifactEncoding", Path)
          .build();
    }
    return ArtifactEncoding{std::move(*ExpectedM)};
  }

  if (*ExpectedType == JSONTypeValueMultiArchSharedLibrary) {
    auto ExpectedM = readMultiArchSharedLibraryFromObject(RootObject);
    if (!ExpectedM) {
      return ErrorBuilder::wrap(ExpectedM.takeError())
          .context(ErrorMessages::ReadingFromFile, "ArtifactEncoding", Path)
          .build();
    }
    return ArtifactEncoding{std::move(*ExpectedM)};
  }

  return ErrorBuilder::create(
             std::errc::invalid_argument,
             ErrorMessages::UnknownArtifactEncodingType, *ExpectedType,
             JSONTypeKey, JSONTypeValueTUSummary, JSONTypeValueLUSummary,
             JSONTypeValueStaticLibrary, JSONTypeValueMultiArchStaticLibrary,
             JSONTypeValueMultiArchSharedLibrary)
      .context(ErrorMessages::ReadingFromFile, "ArtifactEncoding", Path)
      .build();
}

llvm::Error JSONFormat::writeArtifactEncoding(const ArtifactEncoding &E,
                                              llvm::StringRef Path) {
  return std::visit(
      [&](const auto &Enc) -> llvm::Error {
        using T = std::decay_t<decltype(Enc)>;
        if constexpr (std::is_same_v<T, TUSummaryEncoding>) {
          return writeTUSummaryEncoding(Enc, Path);
        } else if constexpr (std::is_same_v<T, LUSummaryEncoding>) {
          return writeLUSummaryEncoding(Enc, Path);
        } else if constexpr (std::is_same_v<T, StaticLibrary>) {
          return writeStaticLibrary(Enc, Path);
        } else if constexpr (std::is_same_v<T, MultiArchStaticLibrary>) {
          return writeMultiArchStaticLibrary(Enc, Path);
        } else {
          static_assert(
              std::is_same_v<T, MultiArchSharedLibrary>,
              "ArtifactEncoding visitor must cover all variant alternatives");
          return writeMultiArchSharedLibrary(Enc, Path);
        }
      },
      E);
}

} // namespace clang::ssaf
