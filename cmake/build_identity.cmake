# Writes build_identity.cc at build time, so editing an input reruns only
# this step and not the configure.
#   cmake -DSOURCE_DIR=… -DINPUTS=… -DTEMPLATE=… -DOUTPUT=… -P build_identity.cmake
# INPUTS holds the hash prefix on its first line and an input path per line.
file(STRINGS "${INPUTS}" _lines)
list(POP_FRONT _lines _runtime_hashes)
foreach(_input IN LISTS _lines)
  file(SHA256 "${SOURCE_DIR}/${_input}" _hash)
  string(APPEND _runtime_hashes "${_input}:${_hash}\n")
endforeach()
string(SHA256 UAGENT_BUILD_ID "${_runtime_hashes}")
configure_file("${TEMPLATE}" "${OUTPUT}" @ONLY)
# Newer than the inputs even when the id is unchanged, so this step settles.
file(TOUCH "${OUTPUT}")
