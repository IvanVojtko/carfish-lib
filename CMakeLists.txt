cmake_minimum_required(VERSION 3.16)
project(CarfishLib VERSION 0.1.0 LANGUAGES CXX
        DESCRIPTION "Android Auto (USB + wireless) and MirrorLink phone-side protocol library for Linux phones")

# Built on its own (CI, packaging) or as a subdirectory of an application.
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR)
    set(CARFISHLIB_TOP_LEVEL ON)
else()
    set(CARFISHLIB_TOP_LEVEL OFF)
endif()

# Without a build type NDEBUG is not defined, and protobuf then adds a debug
# hook in thread-local storage (docs/integration.md, "Build type"). As a
# subproject the application chooses.
if(CARFISHLIB_TOP_LEVEL AND NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(CARFISHLIB_SYSTEM "Build carfish::system (root-side USB gadget switches, DHCP server and connman WiFi helper)" ON)
option(CARFISHLIB_TESTS "Build the unit tests" ${CARFISHLIB_TOP_LEVEL})
option(CARFISHLIB_EXAMPLES "Build the examples" ${CARFISHLIB_TOP_LEVEL})
option(CARFISHLIB_INSTALL "Install the libraries, headers and CMake package" ${CARFISHLIB_TOP_LEVEL})
# Static when embedded in an application (e.g. an RPM build, whose %cmake turns
# BUILD_SHARED_LIBS on, must not end up needing an unpackaged .so).
if(CARFISHLIB_TOP_LEVEL AND BUILD_SHARED_LIBS)
    set(CARFISHLIB_SHARED_DEFAULT ON)
else()
    set(CARFISHLIB_SHARED_DEFAULT OFF)
endif()
option(CARFISHLIB_SHARED "Build shared libraries" ${CARFISHLIB_SHARED_DEFAULT})
if(CARFISHLIB_SHARED)
    set(CARFISHLIB_TYPE SHARED)
else()
    set(CARFISHLIB_TYPE STATIC)
endif()

# Qt 5.6 is what Sailfish OS 5.x ships: no QThread::create, functor
# invokeMethod or qOverload in this code base (see CONTRIBUTING.md).
find_package(Qt5 5.6 REQUIRED COMPONENTS Core Network DBus Gui)
find_package(PkgConfig REQUIRED)
pkg_check_modules(CARFISHLIB_DEPS REQUIRED IMPORTED_TARGET openssl protobuf-lite)
find_program(CARFISHLIB_PROTOC protoc)
if(NOT CARFISHLIB_PROTOC)
    message(FATAL_ERROR "protoc (protobuf-compiler) not found")
endif()

# ---------------------------------------------------------------- protobuf
set(CARFISHLIB_PROTO_DIR ${CMAKE_CURRENT_SOURCE_DIR}/proto)
set(CARFISHLIB_PROTO_GEN ${CMAKE_CURRENT_BINARY_DIR}/proto-gen)
file(MAKE_DIRECTORY ${CARFISHLIB_PROTO_GEN})
set(CARFISHLIB_PROTO_SRCS)
foreach(name aap wireless)
    list(APPEND CARFISHLIB_PROTO_SRCS ${CARFISHLIB_PROTO_GEN}/${name}.pb.cc)
    add_custom_command(
        OUTPUT ${CARFISHLIB_PROTO_GEN}/${name}.pb.cc ${CARFISHLIB_PROTO_GEN}/${name}.pb.h
        COMMAND ${CARFISHLIB_PROTOC} --cpp_out=${CARFISHLIB_PROTO_GEN}
                -I ${CARFISHLIB_PROTO_DIR} ${CARFISHLIB_PROTO_DIR}/${name}.proto
        DEPENDS ${CARFISHLIB_PROTO_DIR}/${name}.proto
        COMMENT "protoc ${name}.proto")
endforeach()

# ------------------------------------------------- carfish::headers (header-only)
add_library(carfishlib_headers INTERFACE)
add_library(carfish::headers ALIAS carfishlib_headers)
target_include_directories(carfishlib_headers INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>)
target_link_libraries(carfishlib_headers INTERFACE Qt5::Core)
target_compile_features(carfishlib_headers INTERFACE cxx_std_17)

# ------------------------------------------- carfish::lib (the application side)
set(CARFISHLIB_PUBLIC_HEADERS
    include/carfish/bluetooth.h
    include/carfish/bluetoothpairer.h
    include/carfish/bluezprofile.h
    include/carfish/credentials.h
    include/carfish/cryptor.h
    include/carfish/framer.h
    include/carfish/identitystore.h
    include/carfish/mirrorlinkgadgetclient.h
    include/carfish/mirrorlinksession.h
    include/carfish/mirrorlinkupnp.h
    include/carfish/mirrorlinkvnc.h
    include/carfish/navigation.h
    include/carfish/pcmgain.h
    include/carfish/session.h
    include/carfish/streams.h
    include/carfish/tcptransport.h
    include/carfish/touchmapper.h
    include/carfish/transport.h
    include/carfish/usbffstransport.h
    include/carfish/usbgadgetclient.h
    include/carfish/wifijoiner.h
    include/carfish/wirelesssetup.h
)
add_library(carfishlib ${CARFISHLIB_TYPE}
    ${CARFISHLIB_PUBLIC_HEADERS}
    src/aap/cryptor.cpp
    src/aap/framer.cpp
    src/aap/session.cpp
    src/mirrorlink/mirrorlinksession.cpp
    src/mirrorlink/mirrorlinkupnp.cpp
    src/mirrorlink/mirrorlinkvnc.cpp
    src/transport/mirrorlinkgadgetclient.cpp
    src/transport/tcptransport.cpp
    src/transport/usbffstransport.cpp
    src/transport/usbgadgetclient.cpp
    src/util/credentials.cpp
    src/util/identitystore.cpp
    src/wireless/bluetoothpairer.cpp
    src/wireless/bluezprofile.cpp
    src/wireless/wifijoiner.cpp
    src/wireless/wirelesssetup.cpp
    ${CARFISHLIB_PROTO_SRCS}
)
add_library(carfish::lib ALIAS carfishlib)
set_target_properties(carfishlib PROPERTIES AUTOMOC ON POSITION_INDEPENDENT_CODE ON
                      VERSION ${PROJECT_VERSION} SOVERSION ${PROJECT_VERSION_MAJOR})
target_include_directories(carfishlib PRIVATE ${CARFISHLIB_PROTO_GEN})
target_link_libraries(carfishlib
    PUBLIC carfishlib_headers Qt5::Core Qt5::Network Qt5::DBus Qt5::Gui
    PRIVATE PkgConfig::CARFISHLIB_DEPS)

# ------------------------------ carfish::system (the privileged, root side)
if(CARFISHLIB_SYSTEM)
    add_library(carfishlib_system ${CARFISHLIB_TYPE}
        include/carfish/system/callercheck.h
        include/carfish/system/dhcp.h
        include/carfish/system/mirrorlinkgadget.h
        include/carfish/system/usbgadget.h
        include/carfish/system/wifihelper.h
        src/system/dhcp.cpp
        src/system/gadgetutil.cpp
        src/system/gadgetutil_p.h
        src/system/mirrorlinkgadget.cpp
        src/system/usbgadget.cpp
        src/system/wifihelper.cpp
    )
    add_library(carfish::system ALIAS carfishlib_system)
    set_target_properties(carfishlib_system PROPERTIES AUTOMOC ON POSITION_INDEPENDENT_CODE ON
                          VERSION ${PROJECT_VERSION} SOVERSION ${PROJECT_VERSION_MAJOR})
    target_link_libraries(carfishlib_system PUBLIC carfishlib_headers Qt5::Core Qt5::DBus)
endif()

# ---------------------------------------------------------- tests / examples
if(CARFISHLIB_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()
if(CARFISHLIB_EXAMPLES)
    add_subdirectory(examples/minimal-phone)
    add_subdirectory(examples/minimal-mirrorlink)
endif()

# ------------------------------------------------------------------ install
if(CARFISHLIB_INSTALL)
    include(GNUInstallDirs)
    include(CMakePackageConfigHelpers)
    set(CARFISHLIB_TARGETS carfishlib_headers carfishlib)
    if(CARFISHLIB_SYSTEM)
        list(APPEND CARFISHLIB_TARGETS carfishlib_system)
    endif()
    set_target_properties(carfishlib_headers PROPERTIES EXPORT_NAME headers)
    set_target_properties(carfishlib PROPERTIES EXPORT_NAME lib)
    if(CARFISHLIB_SYSTEM)
        set_target_properties(carfishlib_system PROPERTIES EXPORT_NAME system)
    endif()
    install(TARGETS ${CARFISHLIB_TARGETS} EXPORT CarfishLibTargets
            ARCHIVE DESTINATION ${CMAKE_INSTALL_LIBDIR}
            LIBRARY DESTINATION ${CMAKE_INSTALL_LIBDIR})
    install(DIRECTORY include/carfish DESTINATION ${CMAKE_INSTALL_INCLUDEDIR})
    install(FILES proto/aap.proto proto/wireless.proto
            DESTINATION ${CMAKE_INSTALL_DATADIR}/carfish-lib/proto)
    install(EXPORT CarfishLibTargets NAMESPACE carfish::
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/CarfishLib)
    configure_package_config_file(cmake/CarfishLibConfig.cmake.in
        ${CMAKE_CURRENT_BINARY_DIR}/CarfishLibConfig.cmake
        INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/CarfishLib)
    write_basic_package_version_file(${CMAKE_CURRENT_BINARY_DIR}/CarfishLibConfigVersion.cmake
        COMPATIBILITY SameMinorVersion)
    install(FILES ${CMAKE_CURRENT_BINARY_DIR}/CarfishLibConfig.cmake
                  ${CMAKE_CURRENT_BINARY_DIR}/CarfishLibConfigVersion.cmake
            DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/CarfishLib)
endif()
