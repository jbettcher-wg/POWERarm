add_executable(powerarm-host-exec powerarm-host-exec.c)
set_target_properties(powerarm-host-exec PROPERTIES
  RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/Bin")

LinkerGC(powerarm-host-exec)

add_custom_command(TARGET powerarm-host-exec POST_BUILD
  COMMAND "${CMAKE_COMMAND}" -E create_symlink
    powerarm-host-exec "${CMAKE_BINARY_DIR}/Bin/powerarm-host-shell"
  COMMENT "Creating powerarm-host-shell symlink")

install(TARGETS powerarm-host-exec RUNTIME
  DESTINATION bin
  COMPONENT Runtime)

install(CODE "
  file(MAKE_DIRECTORY \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/bin\")
  execute_process(COMMAND \"\${CMAKE_COMMAND}\" -E create_symlink
    powerarm-host-exec \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/bin/powerarm-host-shell\")
" COMPONENT Runtime)
