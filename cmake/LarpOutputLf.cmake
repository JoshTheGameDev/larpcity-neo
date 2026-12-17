# Runs larp.exe with its output going to files, as a redirect or the launcher's logs\play.log takes it, and fails if
# a line there ends in \r\n: the Rust's println! and eprintln! end each line in \n alone.
#   LARP  larp.exe
#   OUT   a path prefix for the files written
function(check_lf what file)
  file(READ "${file}" hex HEX)
  # Two hex digits a byte, taken a byte at a time.
  string(LENGTH "${hex}" n)
  set(lines 0)
  set(i 0)
  while(i LESS n)
    string(SUBSTRING "${hex}" ${i} 2 byte)
    if(byte STREQUAL "0d")
      message(FATAL_ERROR "larp ${what}: a \\r in ${file} (lines end in \\r\\n, not \\n as the Rust's)")
    elseif(byte STREQUAL "0a")
      math(EXPR lines "${lines} + 1")
    endif()
    math(EXPR i "${i} + 2")
  endwhile()
  if(lines EQUAL 0)
    message(FATAL_ERROR "larp ${what}: no line in ${file}")
  endif()
endfunction()

# stdout: the version lines.
execute_process(COMMAND "${LARP}" --version OUTPUT_FILE "${OUT}_version.txt" ERROR_FILE "${OUT}_version_err.txt"
  RESULT_VARIABLE rc)
if(NOT rc EQUAL 0)
  message(FATAL_ERROR "larp --version exited ${rc}")
endif()
check_lf("--version" "${OUT}_version.txt")

# stderr: an error with its cause on the lines after it.
execute_process(COMMAND "${LARP}" inspect "${OUT}_no_such_file.exe" OUTPUT_FILE "${OUT}_inspect.txt"
  ERROR_FILE "${OUT}_inspect_err.txt" RESULT_VARIABLE rc)
if(NOT rc EQUAL 1)
  message(FATAL_ERROR "larp inspect on a missing file exited ${rc}, not 1")
endif()
check_lf("inspect (an error)" "${OUT}_inspect_err.txt")
