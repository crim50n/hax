# Build the same static libraries for native MinGW-w64 and Linux cross builds.
cmake_minimum_required(VERSION 3.19)

if(NOT BUILD_DIR)
    set(BUILD_DIR build-windows)
endif()
if(NOT CC)
    set(CC gcc)
endif()
get_filename_component(deps "${BUILD_DIR}/deps" ABSOLUTE)
file(MAKE_DIRECTORY "${deps}")

function(build_library name url sha256)
    set(archive "${deps}/${name}.tar.gz")
    file(DOWNLOAD "${url}/${name}.tar.gz" "${archive}" EXPECTED_HASH "SHA256=${sha256}"
         TLS_VERIFY ON)
    if(NOT IS_DIRECTORY "${deps}/${name}")
        file(ARCHIVE_EXTRACT INPUT "${archive}" DESTINATION "${deps}")
    endif()
    execute_process(
        COMMAND "${CMAKE_COMMAND}" -G Ninja -S "${deps}/${name}" -B "${deps}/${name}-build"
                --log-level=WARNING -DCMAKE_SYSTEM_NAME=Windows "-DCMAKE_C_COMPILER=${CC}"
                -DCMAKE_BUILD_TYPE=Release "-DCMAKE_INSTALL_PREFIX=${deps}/prefix"
                -DBUILD_SHARED_LIBS=OFF ${ARGN}
        COMMAND_ERROR_IS_FATAL ANY)
    execute_process(
        COMMAND "${CMAKE_COMMAND}" --build "${deps}/${name}-build" --target install
        COMMAND_ERROR_IS_FATAL ANY)
    message(STATUS "${name} OK")
endfunction()

# Pinned; see "Version pins" in docs/releasing.md.
set(JANSSON_VERSION 2.15.1)
set(JANSSON_SHA256 0c7114dc0b2d22a670724a1f95922029d7077c19dbf79a584cb8084d2f267f2f)
set(CURL_VERSION 8.23.0)
set(CURL_SHA256 e3de77cfa6367083c776a26647fc9f633b538c06c3baa73d931a252ac8f72b49)

build_library("jansson-${JANSSON_VERSION}"
    "https://github.com/akheron/jansson/releases/download/v${JANSSON_VERSION}" "${JANSSON_SHA256}"
    -DJANSSON_BUILD_DOCS=OFF -DJANSSON_WITHOUT_TESTS=ON)

# HTTP(S) only, using the Windows certificate store through Schannel.
build_library("curl-${CURL_VERSION}" "https://curl.se/download" "${CURL_SHA256}"
    -DCMAKE_INSTALL_LIBDIR=lib -DBUILD_STATIC_LIBS=ON -DBUILD_CURL_EXE=OFF -DBUILD_TESTING=OFF
    -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF -DENABLE_CURL_MANUAL=OFF
    -DCURL_USE_SCHANNEL=ON -DCURL_USE_OPENSSL=OFF -DCURL_ZLIB=OFF
    -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF -DUSE_NGHTTP2=OFF -DUSE_LIBIDN2=OFF
    -DCURL_USE_LIBPSL=OFF -DCURL_USE_LIBSSH2=OFF
    -DCURL_DISABLE_DICT=ON -DCURL_DISABLE_FILE=ON -DCURL_DISABLE_FTP=ON
    -DCURL_DISABLE_GOPHER=ON -DCURL_DISABLE_IMAP=ON -DCURL_DISABLE_IPFS=ON
    -DCURL_DISABLE_LDAP=ON -DCURL_DISABLE_MQTT=ON -DCURL_DISABLE_POP3=ON
    -DCURL_DISABLE_RTSP=ON -DCURL_DISABLE_SMTP=ON -DCURL_DISABLE_TELNET=ON
    -DCURL_DISABLE_TFTP=ON -DCURL_DISABLE_WEBSOCKETS=ON)
