include_guard(GLOBAL)

function(tinyengine_add_ide_headers target directory)
    if(NOT CMAKE_GENERATOR MATCHES "^Visual Studio")
        return()
    endif()
    # Include paths let the compiler find headers, but do not populate VS projects.
    file(GLOB_RECURSE headers CONFIGURE_DEPENDS LIST_DIRECTORIES FALSE
        "${directory}/*.h" "${directory}/*.hpp" "${directory}/*.hxx"
        "${directory}/*.inl" "${directory}/*.inc")
    if(headers)
        target_sources(${target} PRIVATE ${headers})
        set_source_files_properties(${headers} PROPERTIES HEADER_FILE_ONLY TRUE)
        source_group(TREE "${directory}" PREFIX "Header Files" FILES ${headers})
    endif()
endfunction()
