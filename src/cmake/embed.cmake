function(lua_embed output namespace name)
    set(entries "")
    foreach(path IN LISTS ARGN)
        get_filename_component(path "${path}" ABSOLUTE)
        get_filename_component(module "${path}" NAME_WE)
        file(READ "${path}" text)
        string(APPEND entries "    {\"${module}\", R\"luatext(${text})luatext\"},\n")
        set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS "${path}")
    endforeach()
    file(WRITE "${output}.in"
        "#include \"embedded.hpp\"\n\nnamespace ${namespace} {\n\n"
        "std::span<const swiftpal::lua::EmbeddedModule> ${name}() {\n"
        "    static constexpr swiftpal::lua::EmbeddedModule kModules[] = {\n${entries}};\n    return kModules;\n}\n\n}\n")
    configure_file("${output}.in" "${output}" COPYONLY)
endfunction()
