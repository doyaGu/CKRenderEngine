# Renderer logs and the FF JIT cache default to the user configuration
# directory. Point every test registered in the calling directory at a
# build-local directory so test runs never write to the developer's profile.
include_guard(GLOBAL)

function(_ckre_apply_test_user_config directory home)
    get_property(tests DIRECTORY "${directory}" PROPERTY TESTS)
    if (tests)
        set_property(TEST ${tests} DIRECTORY "${directory}" APPEND PROPERTY
                ENVIRONMENT_MODIFICATION "NEMO_USER_CONFIG_HOME=set:${home}")
    endif ()
endfunction()

function(ckre_isolate_test_user_config)
    set(home "${CMAKE_BINARY_DIR}/Testing/user-config")
    file(MAKE_DIRECTORY "${home}")
    cmake_language(EVAL CODE "cmake_language(DEFER DIRECTORY \"${CMAKE_CURRENT_SOURCE_DIR}\" CALL _ckre_apply_test_user_config \"${CMAKE_CURRENT_SOURCE_DIR}\" \"${home}\")")
endfunction()
