add_executable(EGIAmpServerCLI
    main.cpp
)

target_link_libraries(EGIAmpServerCLI PRIVATE
    egiamp_core
)

# macOS: When bundled alongside the GUI .app, allow EGIAmpServerCLI to find liblsl inside the app bundle.
if(APPLE AND EGIAMP_BUILD_GUI AND (NOT DEFINED LSL_BUNDLE_DEPENDENCIES OR LSL_BUNDLE_DEPENDENCIES))
    set_property(TARGET EGIAmpServerCLI APPEND PROPERTY INSTALL_RPATH
        "@executable_path/${PROJECT_NAME}.app/Contents/Frameworks"
    )
endif()

# Post-build: copy config file
add_custom_command(TARGET EGIAmpServerCLI POST_BUILD
    COMMAND ${CMAKE_COMMAND} -E copy_if_different
        "${CMAKE_SOURCE_DIR}/ampserver_config.cfg"
        "$<TARGET_FILE_DIR:EGIAmpServerCLI>"
    COMMENT "Copying config file to CLI build directory"
)

# Windows: copy liblsl.dll
if(WIN32)
    add_custom_command(TARGET EGIAmpServerCLI POST_BUILD
        COMMAND ${CMAKE_COMMAND} -E copy_if_different
            $<TARGET_FILE:LSL::lsl>
            $<TARGET_FILE_DIR:EGIAmpServerCLI>
        COMMENT "Copying liblsl.dll to CLI build directory"
    )
endif()
