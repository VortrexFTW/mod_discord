add_subdirectory(dpp)

# mod_discord's j-generic.cmake forces CMAKE_CXX_VISIBILITY_PRESET to hidden for all
# targets. D++'s DPP_EXPORT macro is a no-op on non-Windows and relies on the compiler's
# default (visible) symbol visibility, so without this override the dpp shared library
# builds with every symbol hidden and linking against it fails with undefined references.
set_target_properties(dpp PROPERTIES CXX_VISIBILITY_PRESET default)

add_subdirectory(mod_discord)
