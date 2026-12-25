cmake_minimum_required(VERSION 3.28...3.31 FATAL_ERROR)

# ==============================================================================
# Driver modules
# ==============================================================================
add_custom_target(drivers)

# The bundled-driver list lives in cmake/Drivers.cmake (single source of
# truth, shared with the driver tests).
include(Drivers)

foreach (DRIVER_NAME ${YADDNSC_DRIVERS})
    message(STATUS "Build driver ${DRIVER_NAME}")

    add_subdirectory(${DRIVER_NAME})

    # Skip configuration if the subdirectory did not create a target
    # (e.g. optional dependency not found).
    if (TARGET ${DRIVER_NAME})

      # Output filename is <name>.so (no lib prefix) so the driver loader can
      # find it by just <name>.  The CMake target is also named <name>.
      set_target_properties(${DRIVER_NAME} PROPERTIES PREFIX "" OUTPUT_NAME "${DRIVER_NAME}"
          CXX_VISIBILITY_PRESET hidden VISIBILITY_INLINES_HIDDEN YES)

      # -----------------------------------------------------------------------
      # Drivers are self-contained plugins: they link only the SDK (per-driver
      # CMakeLists) and never see host-internal headers or compile config.
      # -----------------------------------------------------------------------

      # Driver-specific extra compile options
      target_compile_options(${DRIVER_NAME} PRIVATE -Wall -Wextra -Wpedantic -Werror -Wnon-virtual-dtor)

      # Sanitizer instrumentation (must match the main executable's flags)
      add_sanitizer_flags(${DRIVER_NAME})

      # -----------------------------------------------------------------------
      # Linker options
      # -----------------------------------------------------------------------
      # Strip symbols in Release builds
      target_link_options(${DRIVER_NAME} PRIVATE
                  $<$<CONFIG:Release>:$<$<PLATFORM_ID:Darwin>:-Wl,-S>>
                  $<$<CONFIG:Release>:$<$<NOT:$<PLATFORM_ID:Darwin>>:-Wl,-s>>
              )

      # -----------------------------------------------------------------------
      # Target properties
      # -----------------------------------------------------------------------
      # LTO is incompatible with musl (auto-detected in root FeatureCheck),
      # and only enabled for Release builds to keep Debug/Sanitizer builds fast.
      if (NOT LIBC_MUSL)
        set_target_properties(${DRIVER_NAME} PROPERTIES INTERPROCEDURAL_OPTIMIZATION_RELEASE TRUE)
      endif ()

      # -----------------------------------------------------------------------
      # Aggregate all drivers under the top-level 'drivers' target
      # -----------------------------------------------------------------------
      add_dependencies(drivers ${DRIVER_NAME})

      # -----------------------------------------------------------------------
      # Install rules
      # -----------------------------------------------------------------------
      install(TARGETS ${DRIVER_NAME} LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR}/yaddnsc/drivers COMPONENT runtime)

    endif ()
endforeach ()
