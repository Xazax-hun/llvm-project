set(LLVM_LINK_COMPONENTS
  Option
  Support
  TargetParser
  )

add_clang_tool(clang-ssaf-unsafety-report
  SSAFUnsafetyReport.cpp
  )

clang_target_link_libraries(clang-ssaf-unsafety-report
  PRIVATE
  clangBasic
  clangScalableStaticAnalysisAnalyses
  clangScalableStaticAnalysisCore
  clangScalableStaticAnalysisSourceTransformation
  clangScalableStaticAnalysisTool
  )
