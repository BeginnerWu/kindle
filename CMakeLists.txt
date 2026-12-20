cmake_minimum_required(VERSION 3.16)
project(lightreader C)

set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)

if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE Release)
endif()

set(MBEDTLS_SOURCES
    third_party/mbedtls/library/aes.c
    third_party/mbedtls/library/asn1parse.c
    third_party/mbedtls/library/asn1write.c
    third_party/mbedtls/library/base64.c
    third_party/mbedtls/library/bignum.c
    third_party/mbedtls/library/chacha20.c
    third_party/mbedtls/library/chachapoly.c
    third_party/mbedtls/library/cipher.c
    third_party/mbedtls/library/cipher_wrap.c
    third_party/mbedtls/library/constant_time.c
    third_party/mbedtls/library/ctr_drbg.c
    third_party/mbedtls/library/ecdh.c
    third_party/mbedtls/library/ecdsa.c
    third_party/mbedtls/library/ecp.c
    third_party/mbedtls/library/ecp_curves.c
    third_party/mbedtls/library/entropy.c
    third_party/mbedtls/library/entropy_poll.c
    third_party/mbedtls/library/error.c
    third_party/mbedtls/library/gcm.c
    third_party/mbedtls/library/md.c
    third_party/mbedtls/library/oid.c
    third_party/mbedtls/library/pem.c
    third_party/mbedtls/library/pk.c
    third_party/mbedtls/library/pk_wrap.c
    third_party/mbedtls/library/pkparse.c
    third_party/mbedtls/library/platform.c
    third_party/mbedtls/library/platform_util.c
    third_party/mbedtls/library/poly1305.c
    third_party/mbedtls/library/rsa.c
    third_party/mbedtls/library/rsa_internal.c
    third_party/mbedtls/library/sha1.c
    third_party/mbedtls/library/sha256.c
    third_party/mbedtls/library/sha512.c
    third_party/mbedtls/library/ssl_ciphersuites.c
    third_party/mbedtls/library/ssl_cli.c
    third_party/mbedtls/library/ssl_msg.c
    third_party/mbedtls/library/ssl_tls.c
    third_party/mbedtls/library/x509.c
    third_party/mbedtls/library/x509_crt.c
)
# OBJECT rather than STATIC: the Kindle toolchain image does not ship an
# `ar`/`ranlib` wrapper, and linking the object files directly also lets
# --gc-sections drop unused mbedTLS modules from the final binary.
add_library(mbedtls OBJECT ${MBEDTLS_SOURCES})
target_include_directories(mbedtls PUBLIC third_party/mbedtls/include
                                  PRIVATE third_party/mbedtls/library)
target_compile_options(mbedtls PRIVATE -ffunction-sections -fdata-sections)

# Prototype userspace IPv6 stack (vendored lwIP 2.2.0) over AF_PACKET.
set(LWIP_SOURCES
    third_party/lwip/src/api/err.c
    third_party/lwip/src/core/def.c
    third_party/lwip/src/core/inet_chksum.c
    third_party/lwip/src/core/init.c
    third_party/lwip/src/core/ip.c
    third_party/lwip/src/core/mem.c
    third_party/lwip/src/core/memp.c
    third_party/lwip/src/core/netif.c
    third_party/lwip/src/core/pbuf.c
    third_party/lwip/src/core/raw.c
    third_party/lwip/src/core/stats.c
    third_party/lwip/src/core/sys.c
    third_party/lwip/src/core/tcp.c
    third_party/lwip/src/core/tcp_in.c
    third_party/lwip/src/core/tcp_out.c
    third_party/lwip/src/core/timeouts.c
    third_party/lwip/src/core/udp.c
    third_party/lwip/src/core/ipv6/ethip6.c
    third_party/lwip/src/core/ipv6/icmp6.c
    third_party/lwip/src/core/ipv6/inet6.c
    third_party/lwip/src/core/ipv6/ip6.c
    third_party/lwip/src/core/ipv6/ip6_addr.c
    third_party/lwip/src/core/ipv6/ip6_frag.c
    third_party/lwip/src/core/ipv6/mld6.c
    third_party/lwip/src/core/ipv6/nd6.c
    third_party/lwip/src/netif/ethernet.c
)
add_library(lwip OBJECT ${LWIP_SOURCES})
target_include_directories(lwip PUBLIC
    third_party/lwip/src/include
    tools/ipv6_probe
)
target_compile_options(lwip PRIVATE -ffunction-sections -fdata-sections)

add_executable(ipv6_probe tools/ipv6_probe/ipv6_probe.c)
target_link_libraries(ipv6_probe PRIVATE lwip)
target_compile_options(ipv6_probe PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    -Werror=implicit-function-declaration
    -Werror=incompatible-pointer-types
    -Werror=int-conversion
    -ffunction-sections
    -fdata-sections
)
target_link_options(ipv6_probe PRIVATE -Wl,--gc-sections)

add_executable(lightreader
    src/main.c
    src/probe.c
    src/reader.c
    src/util.c
    src/config.c
    src/font.c
    src/theme.c
    src/text.c
    src/ui.c
    src/fb.c
    src/touch.c
    src/net.c
    src/tls.c
    src/json.c
    src/html.c
    src/image.c
    src/api.c
    src/cache.c
    src/screen.c
    src/pinyin_data.c
    src/ime.c
    src/hw.c
    src/power.c
    src/pdf.c
    src/pdfview.c
    src/download.c
    src/offline.c
    src/quickpanel.c
    src/login.c
    src/app.c
)

target_include_directories(lightreader PRIVATE src)

target_compile_options(lightreader PRIVATE
    -Wall
    -Wextra
    -Wno-unused-parameter
    # GCC 14 turned these three into errors. The Kindle toolchain already is
    # GCC 14+, the CI host compiler may be older, so make them errors here too:
    # the host job then catches what the cross build would reject.
    -Werror=implicit-function-declaration
    -Werror=incompatible-pointer-types
    -Werror=int-conversion
    -ffunction-sections
    -fdata-sections
)

target_link_libraries(lightreader PRIVATE mbedtls m)

target_link_options(lightreader PRIVATE
    -Wl,--gc-sections
)

install(TARGETS lightreader ipv6_probe RUNTIME DESTINATION bin)

# Host-side unit tests. Off by default so the Kindle build stays one binary.
option(LR_BUILD_TESTS "Build the host test binaries" OFF)
if(LR_BUILD_TESTS)
    enable_testing()

    add_executable(lr_text_test tests/text_test.c src/text.c src/util.c)
    target_include_directories(lr_text_test PRIVATE src)
    target_link_libraries(lr_text_test PRIVATE m)
    target_compile_options(lr_text_test PRIVATE
        -Wall
        -Wextra
        -Wno-unused-parameter
        -Werror=implicit-function-declaration
        -Werror=incompatible-pointer-types
        -Werror=int-conversion
    )
    add_test(NAME text COMMAND lr_text_test)

    # The buffer terminator: request bodies built with lr_buf are passed to
    # strlen(), and a dirty heap is what exposed the bug on the device.
    add_executable(lr_buf_test tests/buf_test.c src/util.c)
    target_include_directories(lr_buf_test PRIVATE src)
    target_compile_options(lr_buf_test PRIVATE
        -Wall
        -Wextra
        -Wno-unused-parameter
        -Werror=implicit-function-declaration
        -Werror=incompatible-pointer-types
        -Werror=int-conversion
    )
    add_test(NAME buf COMMAND lr_buf_test)

    # The font test runs against the font that actually ships, so a face whose
    # outlines the rasteriser cannot read fails here instead of on the device.
    add_executable(lr_font_test tests/font_test.c src/font.c src/text.c src/util.c)
    target_include_directories(lr_font_test PRIVATE src)
    target_link_libraries(lr_font_test PRIVATE m)
    target_compile_options(lr_font_test PRIVATE
        -Wall
        -Wextra
        -Wno-unused-parameter
        -Werror=implicit-function-declaration
        -Werror=incompatible-pointer-types
        -Werror=int-conversion
    )
    add_test(NAME font
             COMMAND lr_font_test ${CMAKE_SOURCE_DIR}/package/fonts/wqy-microhei.ttc)

    # font_size is changed on the device by a vertical swipe; the save has to
    # rewrite one line of config.ini and leave credentials and comments alone.
    add_executable(lr_config_test tests/config_test.c src/config.c src/theme.c
                   src/util.c)
    target_include_directories(lr_config_test PRIVATE src)
    target_link_libraries(lr_config_test PRIVATE m)
    target_compile_options(lr_config_test PRIVATE
        -Wall
        -Wextra
        -Wno-unused-parameter
        -Werror=implicit-function-declaration
        -Werror=incompatible-pointer-types
        -Werror=int-conversion
    )
    add_test(NAME config COMMAND lr_config_test)

    add_executable(lr_json_test tests/json_test.c src/json.c src/util.c)
    target_include_directories(lr_json_test PRIVATE src)
    target_compile_options(lr_json_test PRIVATE
        -Wall
        -Wextra
        -Wno-unused-parameter
        -Werror=implicit-function-declaration
        -Werror=incompatible-pointer-types
        -Werror=int-conversion
    )
    add_test(NAME json COMMAND lr_json_test)

    # Offline cache: every put/get pair round-trips, misses stay misses and a
    # torn file is never mistaken for data.
    add_executable(lr_cache_test tests/cache_test.c src/cache.c src/json.c
                   src/util.c)
    target_include_directories(lr_cache_test PRIVATE src)
    target_compile_options(lr_cache_test PRIVATE
        -Wall
        -Wextra
        -Wno-unused-parameter
        -Werror=implicit-function-declaration
        -Werror=incompatible-pointer-types
        -Werror=int-conversion
    )
    add_test(NAME cache COMMAND lr_cache_test)

    # A real loopback server in a thread: framing bugs fail on the host, not on
    # the Kindle. No external dependencies, no ports left open.
    find_package(Threads REQUIRED)
    add_executable(lr_http_test tests/http_test.c src/net.c src/tls.c
                   src/util.c)
    target_include_directories(lr_http_test PRIVATE src)
    target_link_libraries(lr_http_test PRIVATE Threads::Threads mbedtls)
    target_compile_options(lr_http_test PRIVATE
        -Wall
        -Wextra
        -Wno-unused-parameter
        -Werror=implicit-function-declaration
        -Werror=incompatible-pointer-types
        -Werror=int-conversion
    )
    add_test(NAME http COMMAND lr_http_test)

    add_executable(lr_html_test tests/html_test.c src/html.c src/util.c)
    target_include_directories(lr_html_test PRIVATE src)
    target_link_libraries(lr_html_test PRIVATE m)
    target_compile_options(lr_html_test PRIVATE
        -Wall
        -Wextra
        -Wno-unused-parameter
        -Werror=implicit-function-declaration
        -Werror=incompatible-pointer-types
        -Werror=int-conversion
    )
    add_test(NAME html COMMAND lr_html_test)

    # Covers and illustrations: a hand-built BMP, a downscale that must
    # average, and junk that must be rejected without leaking.
    add_executable(lr_image_test tests/image_test.c src/image.c src/util.c)
    target_include_directories(lr_image_test PRIVATE src)
    target_link_libraries(lr_image_test PRIVATE m)
    target_compile_options(lr_image_test PRIVATE
        -Wall
        -Wextra
        -Wno-unused-parameter
        -Werror=implicit-function-declaration
        -Werror=incompatible-pointer-types
        -Werror=int-conversion
    )
    add_test(NAME image COMMAND lr_image_test)

    # Built-in PDF engine: parses a hand-built PDF (classic xref, Flate
    # content stream, image) and checks page count, rotation and pixels.
    add_executable(lr_pdf_test tests/pdf_test.c src/pdf.c src/image.c src/font.c
                   src/util.c)
    target_include_directories(lr_pdf_test PRIVATE src)
    target_link_libraries(lr_pdf_test PRIVATE m)
    target_compile_options(lr_pdf_test PRIVATE
        -Wall
        -Wextra
        -Wno-unused-parameter
        -Werror=implicit-function-declaration
        -Werror=incompatible-pointer-types
        -Werror=int-conversion
    )
    add_test(NAME pdf
             COMMAND lr_pdf_test ${CMAKE_SOURCE_DIR}/package/fonts/wqy-microhei.ttc)

    # Full-book offline cache against a local fake server: chapters/images,
    # resume, PDF detection, unified status and content-preserving deletion.
    add_executable(lr_offline_test tests/offline_test.c src/offline.c
                   src/download.c src/api.c src/net.c src/tls.c src/json.c
                   src/html.c src/cache.c src/util.c)
    target_include_directories(lr_offline_test PRIVATE src)
    target_link_libraries(lr_offline_test PRIVATE Threads::Threads mbedtls m)
    target_compile_options(lr_offline_test PRIVATE
        -Wall
        -Wextra
        -Wno-unused-parameter
        -Werror=implicit-function-declaration
        -Werror=incompatible-pointer-types
        -Werror=int-conversion
    )
    add_test(NAME offline COMMAND lr_offline_test)

    # The API layer against a canned server: login, shelf, SSE toc, chapter,
    # progress and the 401/404 paths.
    add_executable(lr_api_test tests/api_test.c src/api.c src/net.c src/tls.c
                   src/json.c src/util.c)
    target_include_directories(lr_api_test PRIVATE src)
    target_link_libraries(lr_api_test PRIVATE Threads::Threads mbedtls)
    target_compile_options(lr_api_test PRIVATE
        -Wall
        -Wextra
        -Wno-unused-parameter
        -Werror=implicit-function-declaration
        -Werror=incompatible-pointer-types
        -Werror=int-conversion
    )
    add_test(NAME api COMMAND lr_api_test)
endif()
