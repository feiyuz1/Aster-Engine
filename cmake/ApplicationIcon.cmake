include_guard(GLOBAL)

if(WIN32)
    enable_language(RC)
endif()

function(tinyengine_set_application_icon target)
    if(WIN32)
        target_sources(${target} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../assets/branding/aster-engine.rc")
        target_include_directories(${target} PRIVATE "${CMAKE_CURRENT_FUNCTION_LIST_DIR}/../assets/branding")
    endif()
endfunction()
