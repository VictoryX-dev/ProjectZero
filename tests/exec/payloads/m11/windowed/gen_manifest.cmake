# SPDX-License-Identifier: GPL-3.0-or-later
# Writes the G1 authorization manifest for the in-tree windowed conformance application.
# Invoked as: cmake -DEXE=<exe> -DOUT=<manifest.json> -P gen_manifest.cmake
if(NOT EXISTS "${EXE}")
    message(FATAL_ERROR "gen_manifest: executable not found: ${EXE}")
endif()
file(SHA256 "${EXE}" PZ_EXE_SHA256)
string(TOLOWER "${PZ_EXE_SHA256}" PZ_EXE_SHA256)
get_filename_component(PZ_EXE_FILE "${EXE}" NAME)
file(WRITE "${OUT}"
"{
  \"name\": \"${PZ_EXE_FILE}\",
  \"origin\": \"Project Zero in-tree conformance guest\",
  \"license\": \"GPL-3.0-or-later\",
  \"sha256\": \"${PZ_EXE_SHA256}\"
}
")
