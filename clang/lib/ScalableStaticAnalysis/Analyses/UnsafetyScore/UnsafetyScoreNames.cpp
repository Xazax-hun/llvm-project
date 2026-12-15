//===- UnsafetyScoreNames.cpp ---------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The readable names of entities, decoded from their USRs (see
// getReadableNameFromUSR in UnsafetyScoreReport.h).
//
// A USR (clang/lib/UnifiedSymbolResolution/USRGeneration.cpp) is the chain of
// the declaration contexts of a declaration, "@N@llvm@S@Value@F@getName#1",
// after "c:" and, for a declaration with internal linkage, the name of its
// file ("c:a.cpp@F@f#"). Each part has a kind ("N" namespace, "S", "U", "E"
// records, "ST" a class template, "F" a function, "FT" a function template,
// "aN" an anonymous namespace, "Sa" an anonymous record, "@<offset>" the
// offset of a local declaration, a bare "@name" a variable), and records and
// functions are followed by their template arguments and parameters, which
// are types whose records are USRs of their own after "$". The arguments of
// a class template specialization have no end marker, so where a record
// named in a type ends cannot always be known: the decoder guesses (a
// function or a member class that more declaration contexts follow belongs
// to the outer chain). It is an estimate for reports, as their names are.
//
//===----------------------------------------------------------------------===//

#include "clang/ScalableStaticAnalysis/Analyses/UnsafetyScore/UnsafetyScoreReport.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringRef.h"
#include <algorithm>
#include <cstring>
#include <string>

using namespace clang;
using namespace ssaf;

namespace {

// Lists of StringLiterals, not of `const char *`: each comparison with
// those would measure the string again (most of the time of decoding USRs).
constexpr llvm::StringLiteral RecordKinds[] = {
    "S", "U", "E", "ST", "SP", "UT", "UP", "Sa", "Ua", "Ea", "SA", "UA", "EA"};
constexpr llvm::StringLiteral OtherKinds[] = {
    "N", "aN", "NA", "F", "FT", "FI", "T", "M", "UD", "UUV", "UUT", "CT"};

bool isRecordKind(llvm::StringRef K) {
  return llvm::is_contained(RecordKinds, K);
}

bool isKind(llvm::StringRef K) {
  return isRecordKind(K) || llvm::is_contained(OtherKinds, K);
}

/// The builtin types, one letter each (USRGenerator::VisitType).
bool isBuiltin(char C) {
  return llvm::StringRef("vbcuqwsilkjCrWSILKJhfdDQnoOe").contains(C);
}

bool isIdentifierChar(char C) {
  return llvm::isAlnum(C) || C == '_' || static_cast<unsigned char>(C) > 127;
}

class USRDecoder {
public:
  explicit USRDecoder(llvm::StringRef S) : S(S) {}

  std::string decode() {
    if (S.starts_with("objc("))
      return decodeObjC();
    location();
    llvm::SmallVector<std::string, 8> Parts;
    chain(/*Nested=*/false, &Parts);
    // A lambda is an anonymous class whose call operator is named.
    for (size_t I = 0; I + 1 < Parts.size(); ++I)
      if (Parts[I] == "(anonymous)" && Parts[I + 1] == "operator()")
        Parts[I] = "(lambda)";
    return llvm::join(Parts, "::");
  }

private:
  llvm::StringRef S;
  size_t I = 0;
  unsigned Depth = 0;

  /// Bounds the recursion on what no USR has.
  static constexpr unsigned MaxDepth = 64;

  char peek(size_t K = 0) const { return I + K < S.size() ? S[I + K] : 0; }
  bool eof() const { return I >= S.size(); }

  template <typename Pred> llvm::StringRef takeWhile(Pred P) {
    size_t J = I;
    while (J < S.size() && P(S[J]))
      ++J;
    llvm::StringRef R = S.slice(I, J);
    I = J;
    return R;
  }

  llvm::StringRef digits() {
    return takeWhile([](char C) { return llvm::isDigit(C); });
  }

  unsigned count() {
    unsigned N = 0;
    if (digits().getAsInteger(10, N))
      return 0;
    return N;
  }

  /// An identifier, without the substitutions of a pack that may follow it
  /// without a separator ("StringRefS0_").
  llvm::StringRef name() {
    size_t Start = I;
    llvm::StringRef R = takeWhile(isIdentifierChar);
    size_t End = R.size();
    while (End > 2 && R[End - 1] == '_') {
      size_t J = End - 1;
      while (J > 0 && llvm::isDigit(R[J - 1]))
        --J;
      if (J == End - 1 || J == 0 || R[J - 1] != 'S')
        break;
      End = J - 1;
    }
    if (End == 0 || llvm::isDigit(R[End - 1]) || R[End - 1] == '_')
      End = R.size();
    I = Start + End;
    return R.take_front(End);
  }

  struct DepthGuard {
    unsigned &Depth;
    explicit DepthGuard(unsigned &Depth) : Depth(Depth) { ++Depth; }
    ~DepthGuard() { --Depth; }
  };

  /// A type, as USRGenerator::VisitType writes it.
  void type() {
    DepthGuard G(Depth);
    if (Depth > MaxDepth) {
      I = S.size();
      return;
    }
    // Qualifiers, and a pack expansion.
    while (llvm::StringRef("1234567P").contains(peek()) && peek())
      ++I;
    char C = peek();
    if (C == '@' && S.substr(I).starts_with("@BT@")) {
      I += 4;
      takeWhile([](char C) { return !llvm::StringRef("#@>)<$").contains(C); });
      return;
    }
    if (C == 'S' && llvm::isDigit(peek(1))) {
      ++I;
      digits();
      if (peek() == '_')
        ++I;
      return;
    }
    switch (C) {
    case '*':
    case '&':
    case 'B':
    case '<':
      ++I;
      if (C == '&' && peek() == '&')
        ++I;
      // Method qualifiers rather than a type.
      if (!peek() || llvm::StringRef("@#>)").contains(peek()))
        return;
      type();
      return;
    case '[':
    case ']':
      ++I;
      digits();
      type();
      return;
    case '{':
      ++I;
      if (peek() && llvm::StringRef("s*n").contains(peek()))
        ++I;
      digits();
      type();
      return;
    case 'F':
      ++I;
      type();
      if (peek() == '(') {
        ++I;
        while (peek() == '#') {
          ++I;
          type();
        }
        if (peek() == ')')
          ++I;
      }
      if (peek() == '.')
        ++I;
      return;
    case '$':
      ++I;
      chain(/*Nested=*/true, nullptr);
      return;
    case 'Q':
      ++I;
      type();
      return;
    case 't':
      ++I;
      digits();
      if (peek() == '.') {
        ++I;
        digits();
      }
      return;
    case '>': {
      ++I;
      if (peek() == '@')
        chain(/*Nested=*/true, nullptr);
      else if (peek() == 't')
        type();
      templateArguments(count());
      return;
    }
    case '^':
      ++I;
      takeWhile([](char C) { return C != ':'; });
      if (peek() == ':')
        ++I;
      takeWhile([](char C) { return !llvm::StringRef("#@>)$").contains(C); });
      return;
    case ' ':
      ++I;
      return;
    default:
      if (C && isBuiltin(C))
        ++I;
      return;
    }
  }

  /// \p N template arguments, or those up to what is not understood.
  void templateArguments(unsigned N) {
    for (; N && !eof(); --N) {
      size_t Before = I;
      templateArgument();
      if (I == Before)
        return;
    }
  }

  /// A template argument, as USRGenerator::VisitTemplateArgument writes it.
  void templateArgument() {
    DepthGuard G(Depth);
    if (Depth > MaxDepth) {
      I = S.size();
      return;
    }
    char C = peek();
    if (C == 'V') {
      ++I;
      type();
      if (peek() == '-')
        ++I;
      digits();
      return;
    }
    if (C == 'p' && llvm::isDigit(peek(1))) {
      ++I;
      templateArguments(count());
      return;
    }
    if (C == '@') {
      chain(/*Nested=*/true, nullptr);
      return;
    }
    type();
  }

  /// A template parameter list: ">" count ("#" parameter)*.
  void templateParameters() {
    DepthGuard G(Depth);
    if (peek() != '>' || Depth > MaxDepth)
      return;
    ++I;
    for (unsigned N = count(); N && peek() == '#'; --N) {
      ++I;
      if (peek() == 'p')
        ++I;
      char C = peek();
      if (C == 'T') {
        ++I;
      } else if (C == 'N') {
        ++I;
        type();
      } else if (C == 't') {
        ++I;
        templateParameters();
      }
    }
  }

  /// The arguments of a class template specialization: ">" ("#" arg)*.
  bool specializationArguments() {
    if (peek() != '>')
      return false;
    ++I;
    while (peek() == '#') {
      // The end of the parameters of a function before a local class (a
      // lambda), not an argument.
      if (peek(1) == '@') {
        llvm::StringRef Kind = kindAt(I + 1).first;
        if (Kind == "Sa" || Kind == "Ua" ||
            (!Kind.empty() && llvm::all_of(Kind, llvm::isDigit)))
          break;
      }
      ++I;
      templateArgument();
    }
    return true;
  }

  /// The name of a function, without its template arguments and parameters.
  std::string functionName() {
    llvm::StringRef Rest = S.substr(I);
    // Not `operatorName`.
    if (!Rest.consume_front("operator") ||
        (!Rest.empty() && isIdentifierChar(Rest[0])))
      return takeWhile(
                 [](char C) { return !llvm::StringRef("@#<").contains(C); })
          .str();
    I += strlen("operator");
    if (peek() == ' ') {
      llvm::StringRef Word = Rest.drop_front();
      static constexpr llvm::StringLiteral Words[] = {
          "new[]", "delete[]", "new", "delete", "co_await"};
      for (llvm::StringRef W : Words) {
        if (Word.starts_with(W) &&
            (Word.size() == W.size() ||
             llvm::StringRef("#<@").contains(Word[W.size()]))) {
          I += 1 + W.size();
          return ("operator " + W).str();
        }
      }
      // A conversion function: its type, up to its parameters.
      takeWhile([](char C) { return C != '#'; });
      return "operator (conversion)";
    }
    if (Rest.starts_with("\"\""))
      return ("operator" + takeWhile([](char C) {
                return !llvm::StringRef("#<@").contains(C);
              }))
          .str();
    static constexpr llvm::StringLiteral Operators[] = {
        "<=>", "->*", "<<=", ">>=", "()", "[]", "->", "++", "--", "<<",
        ">>",  "<=",  ">=",  "==",  "!=", "&&", "||", "+=", "-=", "*=",
        "/=",  "%=",  "&=",  "|=",  "^=", "+",  "-",  "*",  "/",  "%",
        "^",   "&",   "|",   "~",   "!",  "=",  "<",  ">",  ","};
    for (llvm::StringRef Op : Operators)
      if (Rest.starts_with(Op)) {
        I += Op.size();
        return ("operator" + Op).str();
      }
    return "operator";
  }

  /// What follows the name of a function: its template arguments, parameters
  /// and qualifiers, up to the next part of the chain.
  void signature() {
    if (peek() == '<') {
      ++I;
      while (peek() == '#') {
        ++I;
        templateArgument();
      }
      if (peek() == '>')
        ++I;
    }
    while (!eof() && peek() != '@') {
      if (peek() == '#' || peek() == '.') {
        ++I;
        continue;
      }
      size_t Before = I;
      type();
      if (I == Before)
        ++I; // Qualifiers, and what is not understood.
    }
  }

  /// A file name and offsets of local declarations, before a chain.
  void location() {
    if (peek() && peek() != '@')
      takeWhile([](char C) { return C != '@'; });
  }

  /// The kind of the part of a chain at '@' (at I), and the position after it.
  std::pair<llvm::StringRef, size_t> kindAt(size_t At) const {
    size_t J = At + 1, K = J;
    while (K < S.size() && !llvm::StringRef("@>#$<").contains(S[K]))
      ++K;
    return {S.slice(J, K), K};
  }

  /// Whether a local class follows a function named in a type (a lambda in
  /// it): one that more of the type follows, not its members.
  bool localRecordFollows() {
    while (peek() == '@') {
      auto [Kind, K] = kindAt(I);
      if (llvm::all_of(Kind, llvm::isDigit) && !Kind.empty()) {
        I = K;
        continue;
      }
      static constexpr llvm::StringLiteral Records[] = {"S",  "U",  "E",
                                                        "Sa", "Ua", "Ea"};
      if (!llvm::is_contained(Records, Kind))
        return false;
      I = K;
      if (Kind.size() == 1 && peek() == '@') {
        ++I;
        name();
      }
      specializationArguments();
      return peek() != '@';
    }
    return false;
  }

  /// A chain of declaration contexts; \p Out, if not null, receives the name
  /// of each. \p Nested for one in a type, which ends where the type does.
  void chain(bool Nested, llvm::SmallVectorImpl<std::string> *Out) {
    DepthGuard G(Depth);
    if (Depth > MaxDepth) {
      I = S.size();
      return;
    }
    auto Add = [&](llvm::StringRef Part) {
      if (Out)
        Out->push_back(Part.str());
    };
    if (Nested)
      location();
    bool LastRecord = false, LastArgs = false;
    while (peek() == '@') {
      size_t J = I + 1;
      auto [Kind, K] = kindAt(I);
      char Next = K < S.size() ? S[K] : 0;
      if (!Kind.empty() && llvm::all_of(Kind, llvm::isDigit)) {
        I = K; // The offset of a local declaration.
        continue;
      }
      if (Nested && LastRecord && (Kind == "F" || Kind == "FT")) {
        // A function is not a member of a record named in a type, unless it
        // encloses a local class (a lambda) that follows.
        size_t Save = I;
        I = K + 1;
        if (Kind == "FT")
          templateParameters();
        functionName();
        signature();
        bool Local = localRecordFollows();
        I = Save;
        if (!Local)
          return;
      }
      // An anonymous class after a specialization is a lambda of the outer
      // chain, not a member of the specialization.
      if (Nested && LastRecord && LastArgs && (Kind == "Sa" || Kind == "Ua"))
        return;
      if (Nested && LastRecord && LastArgs &&
          (Kind == "S" || Kind == "U" || Kind == "E") &&
          (!Next || llvm::StringRef("@>#").contains(Next))) {
        // A member class of a specialization named in a type is followed by
        // more of the type; one that more declaration contexts follow is
        // part of the outer chain.
        size_t Save = I;
        I = Next == '@' ? K + 1 : K;
        if (Next == '@')
          name();
        specializationArguments();
        bool Follows = peek() == '@';
        I = Save;
        if (Follows)
          return;
      }
      LastRecord = isRecordKind(Kind);
      static constexpr llvm::StringLiteral Templates[] = {"ST", "SP", "UT",
                                                          "UP"};
      if (llvm::is_contained(Templates, Kind) && Next == '>') {
        I = K;
        templateParameters();
        if (peek() != '@')
          return;
        ++I;
        Add(name());
        LastArgs = specializationArguments();
        if (Nested && peek() != '@')
          return;
        continue;
      }
      LastArgs = false;
      if (Kind == "FT" && Next == '@') {
        I = K + 1;
        templateParameters();
        Add(functionName());
        signature();
        continue;
      }
      if (Kind == "aN") {
        I = K;
        Add("(anonymous namespace)");
        continue;
      }
      if (Kind == "Sa" || Kind == "Ua" || Kind == "Ea") {
        I = K;
        if (Kind == "Ea" && peek() == '@') {
          // Its first enumerator.
          ++I;
          name();
        }
        Add("(anonymous)");
        LastArgs = specializationArguments();
        if (Nested && peek() != '@')
          return;
        continue;
      }
      if (isKind(Kind) && Next == '@') {
        I = K + 1;
        if (Kind == "F") {
          Add(functionName());
          signature();
          continue;
        }
        llvm::StringRef Part = name();
        // The inline namespace of the library's ABI (std::__1), which names
        // drop as lookup does.
        bool Inline = Kind == "N" && Part.size() > 2 &&
                      Part.starts_with("__") &&
                      llvm::all_of(Part.drop_front(2), llvm::isDigit);
        if (!Inline && Kind != "M")
          Add(Part);
        LastArgs = specializationArguments();
        if (Nested && peek() != '@')
          return;
        continue;
      }
      // A variable: "@name".
      I = J;
      Add(name());
      if (peek() == '>')
        specializationArguments();
      if (Nested)
        return;
    }
  }

  /// An Objective-C USR: classes, protocols and categories, "(cs)Name",
  /// then a method or property, "(im)sel:", "(cm)sel", "(py)name".
  std::string decodeObjC() {
    llvm::SmallVector<std::string, 4> Parts;
    llvm::StringRef Rest = S.drop_front(strlen("objc"));
    while (Rest.consume_front("(")) {
      auto [Tag, After] = Rest.split(')');
      size_t End = std::min(After.find('('), After.size());
      llvm::StringRef Name = After.take_front(End);
      // A category names its class first: "(cy)Class@Category".
      if (Tag == "cy")
        Name = Name.split('@').first;
      if (!Name.empty())
        Parts.push_back(Name.str());
      Rest = After.drop_front(End);
    }
    return llvm::join(Parts, "::");
  }
};

} // namespace

std::string ssaf::getReadableNameFromUSR(llvm::StringRef USR,
                                         llvm::StringRef Suffix) {
  USR.consume_front("c:");
  std::string Name = USRDecoder(USR).decode();
  unsigned Index;
  if (!Suffix.getAsInteger(10, Index) && Index > 0)
    Name += "::(parameter " + std::to_string(Index - 1) + ")";
  return Name;
}

std::vector<std::string>
ssaf::nameEntitiesFromUSRs(const UnsafetyScoreResult &Result,
                           const EntityIdTable &Ids) {
  std::vector<std::string> Names;
  for (const ChargedEntity &E : Result.Entities)
    Names.push_back(E.Name);
  Ids.forEach([&](const EntityName &Name, EntityId Id) {
    if (const ChargedEntity *E = Result.getEntity(Id); E && E->Name.empty())
      Names[E - Result.Entities.data()] =
          getReadableNameFromUSR(Name.getUSR(), Name.getSuffix());
  });
  return Names;
}
