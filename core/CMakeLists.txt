add_library(hbc STATIC
    src/parser/parser.cpp
    src/parser/string_table.cpp
    src/parser/function_table.cpp
    src/parser/string_kind.cpp
    src/parser/exception_table.cpp
    src/parser/function_source_table.cpp
    src/parser/cjs_module_table.cpp
    src/parser/bigint_table.cpp
    src/format/identifier_hash.cpp
    src/format/opcodes.cpp
    src/format/opcodes_v94.cpp
    src/format/opcodes_v95.cpp
    src/format/opcodes_v96.cpp
    src/format/opcodes_v98.cpp
    src/format/opcodes_v99.cpp
    src/format/format_version.cpp
    src/format/format_legacy.cpp
    src/format/format_v98.cpp
    src/format/format_v99.cpp
    src/disasm/disasm.cpp
    src/cfg/cfg.cpp
    src/analysis/analysis.cpp
    src/analysis/environments.cpp
    src/analysis/values.cpp
    src/decompiler/ast.cpp
    src/decompiler/cleanup.cpp
    src/decompiler/declare.cpp
    src/decompiler/destructuring.cpp
    src/decompiler/join.cpp
    src/decompiler/names.cpp
    src/decompiler/split.cpp
    src/decompiler/shapes.cpp
    src/decompiler/decompiler.cpp
    src/decompiler/expression.cpp
    src/decompiler/local_facts.cpp
    src/decompiler/loop_scopes.cpp
    src/decompiler/step_generator.cpp
    src/decompiler/structurer.cpp
    src/patcher/patcher.cpp
    src/patcher/module.cpp
    src/util/sha1.cpp
    src/util/slp.cpp
)

target_include_directories(hbc
    PUBLIC  ${CMAKE_CURRENT_SOURCE_DIR}/include
    PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src
)

# libhbc is linked into the Python module (a shared object), so it must be
# position-independent. Not needed on macOS, required on Linux.
set_target_properties(hbc PROPERTIES POSITION_INDEPENDENT_CODE ON)

target_compile_options(hbc PRIVATE -Wall -Wextra -Wpedantic)
