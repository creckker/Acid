include_guard()

include(${CMAKE_CURRENT_SOURCE_DIR}/cmake/utils.cmake)

file(READ ${CMAKE_CURRENT_SOURCE_DIR}/qpm2.json PACKAGE_JSON)

string(JSON PACKAGE_NAME GET ${PACKAGE_JSON} id)
string(JSON PACKAGE_ID GET ${PACKAGE_JSON} id)
string(JSON PACKAGE_VERSION GET ${PACKAGE_JSON} version)

message(STATUS "PACKAGE NAME: ${PACKAGE_NAME}")
message(STATUS "PACKAGE VERSION: ${PACKAGE_VERSION}")

set(EXTERN_DIR ${CMAKE_CURRENT_SOURCE_DIR}/extern)
set(SHARED_DIR ${CMAKE_CURRENT_SOURCE_DIR}/shared)

cmake_language(DEFER DIRECTORY ${CMAKE_SOURCE_DIR} CALL _setup_qpm_project())
function(_setup_qpm_project)
    target_compile_options(${CMAKE_PROJECT_NAME} PRIVATE
        -fdeclspec
    )

    target_compile_definitions(${CMAKE_PROJECT_NAME} PRIVATE
        NEED_UNSAFE_CSHARP
        FMT_HEADER_ONLY
        UNITY_2022
    )

    file(GLOB QPM_PKG_DIRS LIST_DIRECTORIES true "${EXTERN_DIR}/includes/*")
    set(QPM_INCLUDE_DIRS
        ${EXTERN_DIR}/includes
        ${EXTERN_DIR}/includes/libil2cpp/libil2cpp
        ${EXTERN_DIR}/includes/libil2cpp/il2cpp
    )
    foreach(PKG_DIR ${QPM_PKG_DIRS})
        if(IS_DIRECTORY "${PKG_DIR}")
            list(APPEND QPM_INCLUDE_DIRS "${PKG_DIR}")
            if(IS_DIRECTORY "${PKG_DIR}/include")
                list(APPEND QPM_INCLUDE_DIRS "${PKG_DIR}/include")
            endif()
        endif()
    endforeach()

    target_include_directories(${CMAKE_PROJECT_NAME} SYSTEM PRIVATE ${QPM_INCLUDE_DIRS})

    file(GLOB QPM_LIBS "${EXTERN_DIR}/libs/*.so")
    target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE ${QPM_LIBS})
endfunction(_setup_qpm_project)
