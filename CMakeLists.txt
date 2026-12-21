# The following lines of boilerplate have to be in your project's CMakeLists
# in this exact order for cmake to work correctly
cmake_minimum_required(VERSION 3.5)

# Merge every PEM/CRT under main/certs into server_root.pem so the firmware
# keeps the original alpha.10 trust-store naming while automatically appending
# all private certificates found in that directory.
set(PROJECT_CERT_DIR "${CMAKE_CURRENT_LIST_DIR}/main/certs")
set(PROJECT_CERT_BUNDLE "${PROJECT_CERT_DIR}/server_root.pem")
file(MAKE_DIRECTORY "${PROJECT_CERT_DIR}")

file(GLOB PROJECT_CERT_FILES RELATIVE "${PROJECT_CERT_DIR}" "${PROJECT_CERT_DIR}/*")
list(SORT PROJECT_CERT_FILES)

set(PROJECT_CERT_BUNDLE_CONTENT "")
foreach(cert_name IN LISTS PROJECT_CERT_FILES)
    set(cert_path "${PROJECT_CERT_DIR}/${cert_name}")
    if(IS_DIRECTORY "${cert_path}")
        continue()
    endif()
    if(cert_name STREQUAL "server_root.pem" OR cert_name STREQUAL "generated_bundle.pem")
        continue()
    endif()
    if(NOT cert_name MATCHES "\\.(pem|crt)(\\..*)?$")
        continue()
    endif()
    file(READ "${cert_path}" cert_content)
    string(APPEND PROJECT_CERT_BUNDLE_CONTENT "${cert_content}")
    if(NOT cert_content MATCHES "\n$")
        string(APPEND PROJECT_CERT_BUNDLE_CONTENT "\n")
    endif()
endforeach()

file(WRITE "${PROJECT_CERT_BUNDLE}" "${PROJECT_CERT_BUNDLE_CONTENT}")

# (Not part of the boilerplate)
# This example uses an extra component for common functions such as Wi-Fi and Ethernet connection.
# set(EXTRA_COMPONENT_DIRS $ENV{IDF_PATH}/examples/common_components/protocol_examples_common)

include($ENV{IDF_PATH}/tools/cmake/project.cmake)


project(esp-miner)
