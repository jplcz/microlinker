# SPDX-FileCopyrightText: 2026 Jarosław Pelczar <jarek@jpelczar.com>
#
# SPDX-License-Identifier: BSD-2-Clause

include(CMakePackageConfigHelpers)

set(JPLCZ_MICROLINKER_INSTALL_CMAKEDIR "${CMAKE_INSTALL_LIBDIR}/cmake/jplcz_microlinker" CACHE STRING
    "Install destination for the jplcz_microlinker CMake package (relative to CMAKE_INSTALL_PREFIX)")

set(_jplcz_microlinker_install_targets jplcz_microlinker)
list(APPEND _jplcz_microlinker_install_targets jplcz_microlinker_runtime)
set_target_properties(jplcz_microlinker_runtime PROPERTIES EXPORT_NAME runtime)
if(TARGET jplcz_microlinker_os_linux)
    list(APPEND _jplcz_microlinker_install_targets jplcz_microlinker_os_linux)
endif()

install(DIRECTORY include/ DESTINATION "${CMAKE_INSTALL_INCLUDEDIR}")
install(FILES LICENSE README.md DESTINATION "${CMAKE_INSTALL_DOCDIR}")
install(TARGETS ${_jplcz_microlinker_install_targets}
    EXPORT jplcz_microlinkerTargets
    ARCHIVE DESTINATION "${CMAKE_INSTALL_LIBDIR}"
)
install(EXPORT jplcz_microlinkerTargets
    NAMESPACE jplcz_microlinker::
    DESTINATION "${JPLCZ_MICROLINKER_INSTALL_CMAKEDIR}"
)

configure_package_config_file(
    "${CMAKE_CURRENT_LIST_DIR}/jplcz_microlinkerConfig.cmake.in"
    "${PROJECT_BINARY_DIR}/jplcz_microlinkerConfig.cmake"
    INSTALL_DESTINATION "${JPLCZ_MICROLINKER_INSTALL_CMAKEDIR}"
)
write_basic_package_version_file(
    "${PROJECT_BINARY_DIR}/jplcz_microlinkerConfigVersion.cmake"
    COMPATIBILITY SameMinorVersion
)
install(FILES
    "${PROJECT_BINARY_DIR}/jplcz_microlinkerConfig.cmake"
    "${PROJECT_BINARY_DIR}/jplcz_microlinkerConfigVersion.cmake"
    DESTINATION "${JPLCZ_MICROLINKER_INSTALL_CMAKEDIR}"
)
