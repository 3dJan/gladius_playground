
# The GladiusLib C-API component is a shared library loaded at runtime by the
# native targets. Browser builds link everything into a single Wasm module and
# vcpkg's wasm32 archives are not relocatable, so the shared library cannot be
# produced there.
if(NOT EMSCRIPTEN)
  add_subdirectory(GladiusLib_component/Implementations/Cpp)

  install(DIRECTORY GladiusLib_component/Bindings/ DESTINATION ${INSTALL_PREFIX}/bindings/)
  install(DIRECTORY GladiusLib_component/Implementations/Cpp/Interfaces/ DESTINATION ${INSTALL_PREFIX}/bindings/CppDynamic/)
endif()
