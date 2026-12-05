# SPDX-License-Identifier: GPL-3.0-or-later
# octomx-i2p: the I2P router OctoMX starts while I2P is on. A program of its own around i2pd's
# libraries (BSD-3-Clause, https://github.com/PurpleI2P/i2pd). Not part of the main build:
# tools/build-i2pd.sh fetches the pinned sources and builds it for one platform.
#   I2PD_SRC    unpacked i2pd sources
#   BOOST_SRC   unpacked Boost sources (program_options is compiled from them)
cmake_minimum_required(VERSION 3.21)
project(octomx_i2p CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

find_package(Threads REQUIRED)
find_package(OpenSSL 3 REQUIRED)
find_package(ZLIB REQUIRED)

file(GLOB SOURCES CONFIGURE_DEPENDS
    ${I2PD_SRC}/libi2pd/*.cpp ${I2PD_SRC}/libi2pd_client/*.cpp ${I2PD_SRC}/i18n/*.cpp
    ${BOOST_SRC}/libs/program_options/src/*.cpp)
list(FILTER SOURCES EXCLUDE REGEX "winmain\\.cpp$")
# its own torrent client, web console, control port and UPnP are not compiled in
list(FILTER SOURCES EXCLUDE REGEX "Torrent[^/]*\\.cpp$")

# [i2p-1] the one change to i2pd: the SAM bridge lets in only the program that started octomx-i2p (it has no
# password; client_check.cpp tells who is at the other end). Made here, so that the build stops when the
# sources do not look as expected
list(FILTER SOURCES EXCLUDE REGEX "libi2pd_client/SAM\\.cpp$")
file(READ ${I2PD_SRC}/libi2pd_client/SAM.cpp SAM_CPP)
set(SAM_OLD "\t\t\t\tLogPrint (eLogDebug, \"SAM: New connection from \", ep);\n\t\t\t\tAddSocket (socket);\n\t\t\t\tsocket->ReceiveHandshake ();\n")
set(SAM_NEW "\t\t\t\tauto to = socket->GetSocket ().local_endpoint (ec);\n\t\t\t\tif (ec || !SAMClientAllowed (ep, to))\n\t\t\t\t{\n\t\t\t\t\tLogPrint (eLogWarning, \"SAM: another program was not let in: \", ep);\n\t\t\t\t\tsocket->GetSocket ().close (ec);\n\t\t\t\t}\n\t\t\t\telse\n\t\t\t\t{\n${SAM_OLD}\t\t\t\t}\n")
set(SAM_AT "\tvoid SAMBridge::HandleAccept(")
string(FIND "${SAM_CPP}" "${SAM_OLD}" at_old)
string(FIND "${SAM_CPP}" "${SAM_AT}" at_fn)
if(at_old EQUAL -1 OR at_fn EQUAL -1)
    message(FATAL_ERROR "i2pd's SAM.cpp is not as expected: the check of SAM clients cannot be added")
endif()
string(REPLACE "${SAM_OLD}" "${SAM_NEW}" SAM_CPP "${SAM_CPP}")
string(REPLACE "${SAM_AT}" "\tbool SAMClientAllowed (const boost::asio::ip::tcp::endpoint & from, const boost::asio::ip::tcp::endpoint & to);\n\n${SAM_AT}" SAM_CPP "${SAM_CPP}")
file(WRITE ${CMAKE_CURRENT_BINARY_DIR}/SAM.cpp.new "${SAM_CPP}")
configure_file(${CMAKE_CURRENT_BINARY_DIR}/SAM.cpp.new ${CMAKE_CURRENT_BINARY_DIR}/SAM.cpp COPYONLY)

# the certificates that sign the first list of routers, inside the program (written into its data folder)
file(GLOB CERTS CONFIGURE_DEPENDS RELATIVE ${I2PD_SRC}/contrib/certificates
    ${I2PD_SRC}/contrib/certificates/reseed/*.crt ${I2PD_SRC}/contrib/certificates/family/*.crt)
set(CERT_CPP "// generated from contrib/certificates\n#include \"certificates.h\"\nconst Certificate kCertificates[] = {\n")
foreach(c IN LISTS CERTS)
    file(READ ${I2PD_SRC}/contrib/certificates/${c} text)
    string(APPEND CERT_CPP "{\"${c}\", R\"PEM(${text})PEM\"},\n")
endforeach()
string(APPEND CERT_CPP "{nullptr, nullptr}};\n")
file(CONFIGURE OUTPUT ${CMAKE_CURRENT_BINARY_DIR}/certificates.cpp CONTENT "${CERT_CPP}" @ONLY)

add_executable(octomx-i2p main.cpp client_check.cpp ${CMAKE_CURRENT_BINARY_DIR}/certificates.cpp ${CMAKE_CURRENT_BINARY_DIR}/SAM.cpp ${SOURCES})
target_include_directories(octomx-i2p PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${I2PD_SRC}/libi2pd ${I2PD_SRC}/libi2pd_client ${I2PD_SRC}/i18n)
target_include_directories(octomx-i2p SYSTEM PRIVATE ${BOOST_SRC})
target_compile_definitions(octomx-i2p PRIVATE NO_TORRENTS STD_FILESYSTEM=1 OPENSSL_SUPPRESS_DEPRECATED BOOST_ALL_NO_LIB)
target_compile_options(octomx-i2p PRIVATE -w)   # other people's code: not our warnings
set_source_files_properties(main.cpp client_check.cpp PROPERTIES COMPILE_OPTIONS "-Wall;-Wextra;-Wno-unused-parameter")
target_link_libraries(octomx-i2p PRIVATE OpenSSL::SSL OpenSSL::Crypto ZLIB::ZLIB Threads::Threads)
if(WIN32)
    target_compile_definitions(octomx-i2p PRIVATE WIN32_LEAN_AND_MEAN NOMINMAX _WIN32_WINNT=0x0A00)
    target_link_libraries(octomx-i2p PRIVATE ws2_32 mswsock wsock32 iphlpapi crypt32 bcrypt shlwapi shell32 ole32 winmm)
    target_link_options(octomx-i2p PRIVATE -static -Wl,--strip-all)
elseif(APPLE)
    target_compile_definitions(octomx-i2p PRIVATE MAC_OSX)
else()
    target_link_options(octomx-i2p PRIVATE -static-libstdc++ -static-libgcc -Wl,--gc-sections)
endif()
install(TARGETS octomx-i2p RUNTIME DESTINATION bin)
