set(LLVM_LINK_COMPONENTS
  Support
  )

# The AST predicates and pointer-safety policies behind the WebKit checkers.
# They do not depend on the analyzer core, so tools other than the analyzer
# can apply the same rules.
add_clang_library(clangStaticAnalyzerWebKitSupport
  ASTUtils.cpp
  PtrTypesSemantics.cpp
  RawPtrRefCheckerRules.cpp
  RawPtrRefSafetyModel.cpp

  LINK_LIBS
  clangAST
  clangAnalysis
  clangAnalysisLifetimeSafety
  clangBasic
  )
