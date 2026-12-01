# Bootstraps CPM.cmake: downloads the pinned release to CPM_DOWNLOAD_LOCATION (unless a usable copy is
# already there) and includes it.
#
# A failed file(DOWNLOAD) raises no error and may leave an empty file behind, which would satisfy EXISTS
# forever and make configure die later with a misleading `Unknown CMake command "CPMAddPackage"`.
# So an empty file counts as "not downloaded", every attempt is checked, and a partial file is removed.
#
# Inputs: CPM_DOWNLOAD_VERSION, CPM_DOWNLOAD_LOCATION; optional CPM_DOWNLOAD_BASE_URL (mirror/testing).

if(NOT CPM_DOWNLOAD_BASE_URL)
    set(CPM_DOWNLOAD_BASE_URL "https://github.com/cpm-cmake/CPM.cmake/releases/download")
endif()
set(CPM_DOWNLOAD_URL "${CPM_DOWNLOAD_BASE_URL}/v${CPM_DOWNLOAD_VERSION}/CPM.cmake")

# SHA-256 of the released CPM.cmake, pinned per version; a version not listed is downloaded unverified.
set(CPM_DOWNLOAD_SHA256_0.40.2 "c8cdc32c03816538ce22781ed72964dc864b2a34a310d3b7104812a5ca2d835d")
set(CPM_DOWNLOAD_SHA256 "${CPM_DOWNLOAD_SHA256_${CPM_DOWNLOAD_VERSION}}")

set(CPM_DOWNLOAD_ATTEMPTS 3)

if(EXISTS "${CPM_DOWNLOAD_LOCATION}")
    file(SIZE "${CPM_DOWNLOAD_LOCATION}" _cpm_size)
    if(_cpm_size EQUAL 0)
        message(STATUS "Ignoring empty ${CPM_DOWNLOAD_LOCATION} (an earlier download failed)")
        file(REMOVE "${CPM_DOWNLOAD_LOCATION}")
    endif()
endif()

if(NOT EXISTS "${CPM_DOWNLOAD_LOCATION}")
    message(STATUS "Downloading CPM.cmake to ${CPM_DOWNLOAD_LOCATION}")
    foreach(_cpm_attempt RANGE 1 ${CPM_DOWNLOAD_ATTEMPTS})
        file(DOWNLOAD "${CPM_DOWNLOAD_URL}" "${CPM_DOWNLOAD_LOCATION}"
             STATUS _cpm_status
             TIMEOUT 60
             INACTIVITY_TIMEOUT 15
             TLS_VERIFY ON)
        list(GET _cpm_status 0 _cpm_code)
        # Verified by hand rather than through EXPECTED_HASH, which turns a failed download into a
        # hard error and would bypass the retries and the message below.
        if(_cpm_code EQUAL 0 AND CPM_DOWNLOAD_SHA256)
            file(SHA256 "${CPM_DOWNLOAD_LOCATION}" _cpm_hash)
            if(NOT _cpm_hash STREQUAL CPM_DOWNLOAD_SHA256)
                set(_cpm_code 1)
                set(_cpm_status "1;SHA256 mismatch: got ${_cpm_hash}, expected ${CPM_DOWNLOAD_SHA256}")
            endif()
        endif()
        if(_cpm_code EQUAL 0)
            break()
        endif()
        file(REMOVE "${CPM_DOWNLOAD_LOCATION}")
        message(STATUS "CPM.cmake download attempt ${_cpm_attempt}/${CPM_DOWNLOAD_ATTEMPTS} failed: ${_cpm_status}")
    endforeach()
    if(NOT _cpm_code EQUAL 0)
        message(FATAL_ERROR
            "Could not download CPM.cmake from ${CPM_DOWNLOAD_URL}: ${_cpm_status}\n"
            "Offline workaround: place CPM.cmake v${CPM_DOWNLOAD_VERSION} at ${CPM_DOWNLOAD_LOCATION} by hand, "
            "or set CPM_DOWNLOAD_LOCATION to an existing copy.")
    endif()
endif()

include("${CPM_DOWNLOAD_LOCATION}")
