cmake_minimum_required(VERSION 3.25)

project(BromaIDA
    VERSION 9.0.0
    DESCRIPTION "Broma support for IDA"
    HOMEPAGE_URL "https://github.com/Stazzical/BromaIDA"
    LANGUAGES CXX
)

list(PREPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_LIST_DIR}/cmake")

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)
set(CMAKE_POSITION_INDEPENDENT_CODE ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(BROMAIDA_BUILD_PLUGIN "Build the IDA plugin (needs the IDA SDK)" ON)
option(BROMAIDA_BUILD_SDKGEN "Build the SDK header generator and the layout checker (need libclang)" OFF)
option(BROMAIDA_WARNINGS_AS_ERRORS "Treat warnings as errors" OFF)
set(BROMAIDA_IDASDK_DIR "" CACHE PATH
    "Path to an IDA SDK checkout (the folder holding src/). Defaults to $IDASDK, then to a pinned download.")
set(BROMAIDA_QT_VERSION "6.8" CACHE STRING "Qt major.minor of the IDA release (IDA 9.4 ships 6.8)")
set(BROMAIDA_QT_DIR "" CACHE PATH "Qt kit to build against, e.g. ~/Qt/6.8.2/gcc_64. Defaults to $QT_ROOT_DIR, then ~/Qt.")
option(BROMAIDA_ALLOW_NEWER_QT "Allow a Qt newer than IDA's; the plugin may then fail to load" OFF)
set(BROMAIDA_IDASDK_TAG "v9.4.0-sdk.1" CACHE STRING "IDA SDK tag to download when no SDK is given")

include(BromaIDADependencies)
include(BromaIDAWarnings)

file(GLOB_RECURSE BROMAIDA_CORE_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/src/core/*.cpp)
file(GLOB_RECURSE BROMAIDA_PLUGIN_SOURCES CONFIGURE_DEPENDS ${PROJECT_SOURCE_DIR}/src/ida/*.cpp)

configure_file(
    ${PROJECT_SOURCE_DIR}/include/bromaida/version.hpp.in
    ${PROJECT_BINARY_DIR}/generated/bromaida/version.hpp
    @ONLY
)

add_library(bromaida_core STATIC ${BROMAIDA_CORE_SOURCES})
add_library(bromaida::core ALIAS bromaida_core)
target_include_directories(bromaida_core PUBLIC
    ${PROJECT_SOURCE_DIR}/include
    ${PROJECT_BINARY_DIR}/generated
)
target_compile_features(bromaida_core PUBLIC cxx_std_23)
target_link_libraries(bromaida_core PUBLIC Broma GeodeResult fmt::fmt glaze::glaze asp)
bromaida_enable_warnings(bromaida_core)

if(BROMAIDA_BUILD_PLUGIN)
    ida_add_plugin(bromaida
        TYPE QT
        QT_COMPONENTS Core Gui Widgets
        SOURCES ${BROMAIDA_PLUGIN_SOURCES}
        DEFINES
            # IDA's Qt is built inside a namespace; the plugin has to speak it
            QT_NAMESPACE=QT
            QT_NO_KEYWORDS
        LIBRARIES bromaida::core
    )
    target_include_directories(bromaida PRIVATE ${PROJECT_SOURCE_DIR}/src/ida)

    # IDA already has Qt loaded: never let a build-tree RPATH pull in a second copy
    set_target_properties(bromaida PROPERTIES SKIP_BUILD_RPATH ON)

    if(WIN32)
        # the namespaced symbols live in the import libraries Hex-Rays ships with the SDK
        target_link_libraries(bromaida PRIVATE
            ${IDA_LIB_DIR}/../${IDA_ARCH}_win_qt/Qt6Core.lib
            ${IDA_LIB_DIR}/../${IDA_ARCH}_win_qt/Qt6Gui.lib
            ${IDA_LIB_DIR}/../${IDA_ARCH}_win_qt/Qt6Widgets.lib)
    elseif(APPLE)
        # resolved against IDA's own Qt frameworks when the plugin is loaded
        target_link_options(bromaida PRIVATE -undefined dynamic_lookup)
    endif()

    # The plugin looks for its data (profiles, SDK bundles, STL flavors) in a "bromaida" folder next to itself.
    add_custom_command(TARGET bromaida POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_directory
            ${PROJECT_SOURCE_DIR}/data $<TARGET_FILE_DIR:bromaida>/bromaida
        COMMENT "Copying profiles, SDK bundles and STL flavors next to the plugin"
    )
    install(TARGETS bromaida DESTINATION plugins)
    install(DIRECTORY ${PROJECT_SOURCE_DIR}/data/ DESTINATION plugins/bromaida)
endif()

if(BROMAIDA_BUILD_SDKGEN)
    # libclang (the stable C API): any LLVM 14+ works
    find_path(BROMAIDA_CLANG_INCLUDE_DIR clang-c/Index.h PATH_SUFFIXES llvm clang)
    find_library(BROMAIDA_CLANG_LIBRARY NAMES clang libclang)
    if(NOT BROMAIDA_CLANG_INCLUDE_DIR OR NOT BROMAIDA_CLANG_LIBRARY)
        message(FATAL_ERROR "The SDK generator and layout checker need libclang (clang-c/Index.h and libclang). "
                            "Install LLVM's development package or build with -DBROMAIDA_BUILD_SDKGEN=OFF.")
    endif()

    foreach(_tool sdkgen layoutcheck)
        add_executable(bromaida_${_tool} tools/${_tool}/main.cpp)
        set_target_properties(bromaida_${_tool} PROPERTIES OUTPUT_NAME bromaida-${_tool})
        target_include_directories(bromaida_${_tool} SYSTEM PRIVATE ${BROMAIDA_CLANG_INCLUDE_DIR})
        target_link_libraries(bromaida_${_tool} PRIVATE bromaida::core ${BROMAIDA_CLANG_LIBRARY})
        target_compile_definitions(bromaida_${_tool} PRIVATE BROMAIDA_DATA_DIR="${PROJECT_SOURCE_DIR}/data")
        bromaida_enable_warnings(bromaida_${_tool})
    endforeach()
    target_compile_definitions(bromaida_sdkgen PRIVATE BROMAIDA_SDKGEN_STUBS="${PROJECT_SOURCE_DIR}/tools/sdkgen/stubs")
endif()
