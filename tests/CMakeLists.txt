find_package(Qt5 REQUIRED COMPONENTS Test)

add_executable(test_framer test_framer.cpp)
target_link_libraries(test_framer carfish::lib Qt5::Test)
set_target_properties(test_framer PROPERTIES AUTOMOC ON)
add_test(NAME framer COMMAND test_framer)

add_executable(test_bluetooth test_bluetooth.cpp)
target_link_libraries(test_bluetooth carfish::headers Qt5::Test)
set_target_properties(test_bluetooth PROPERTIES AUTOMOC ON)
add_test(NAME bluetooth COMMAND test_bluetooth)

# Session against a scripted head unit (scriptedheadunit.h); uses the
# generated protobuf classes, which are private to the library.
add_executable(test_session_bluetooth test_session_bluetooth.cpp scriptedheadunit.h)
target_include_directories(test_session_bluetooth PRIVATE ${CARFISHLIB_PROTO_GEN})
target_link_libraries(test_session_bluetooth carfish::lib PkgConfig::CARFISHLIB_DEPS Qt5::Test)
set_target_properties(test_session_bluetooth PROPERTIES AUTOMOC ON)
add_test(NAME session_bluetooth COMMAND test_session_bluetooth)

# The touch mapping rules (header only), against the head units we have logs from.
add_executable(test_touchmapper test_touchmapper.cpp)
target_link_libraries(test_touchmapper carfish::headers Qt5::Test)
set_target_properties(test_touchmapper PROPERTIES AUTOMOC ON)
add_test(NAME touchmapper COMMAND test_touchmapper)

add_executable(test_credentials test_credentials.cpp)
target_link_libraries(test_credentials carfish::lib Qt5::Test PkgConfig::CARFISHLIB_DEPS)
set_target_properties(test_credentials PROPERTIES AUTOMOC ON)
add_test(NAME credentials COMMAND test_credentials)

add_executable(test_session_handshake test_session_handshake.cpp scriptedheadunit.h)
target_include_directories(test_session_handshake PRIVATE ${CARFISHLIB_PROTO_GEN})
target_link_libraries(test_session_handshake carfish::lib PkgConfig::CARFISHLIB_DEPS Qt5::Test)
set_target_properties(test_session_handshake PROPERTIES AUTOMOC ON)
add_test(NAME session_handshake COMMAND test_session_handshake)

# Media audio: the codec asked for, AAC framing, the setup watchdog.
add_executable(test_session_audio test_session_audio.cpp scriptedheadunit.h)
target_include_directories(test_session_audio PRIVATE ${CARFISHLIB_PROTO_GEN})
target_link_libraries(test_session_audio carfish::lib PkgConfig::CARFISHLIB_DEPS Qt5::Test)
set_target_properties(test_session_audio PROPERTIES AUTOMOC ON)
add_test(NAME session_audio COMMAND test_session_audio)

# Video flow control: frames wait for the head unit's acks instead of being dropped.
add_executable(test_session_video test_session_video.cpp scriptedheadunit.h)
target_include_directories(test_session_video PRIVATE ${CARFISHLIB_PROTO_GEN})
target_link_libraries(test_session_video carfish::lib PkgConfig::CARFISHLIB_DEPS Qt5::Test)
set_target_properties(test_session_video PROPERTIES AUTOMOC ON)
add_test(NAME session_video COMMAND test_session_video)

# The voice button and the car's microphone: when it opens, that it closes again.
add_executable(test_session_microphone test_session_microphone.cpp scriptedheadunit.h)
target_include_directories(test_session_microphone PRIVATE ${CARFISHLIB_PROTO_GEN})
target_link_libraries(test_session_microphone carfish::lib PkgConfig::CARFISHLIB_DEPS Qt5::Test)
set_target_properties(test_session_microphone PROPERTIES AUTOMOC ON)
add_test(NAME session_microphone COMMAND test_session_microphone)

# Which car sensors are asked for, and the car's speed.
add_executable(test_session_sensors test_session_sensors.cpp scriptedheadunit.h)
target_include_directories(test_session_sensors PRIVATE ${CARFISHLIB_PROTO_GEN})
target_link_libraries(test_session_sensors carfish::lib PkgConfig::CARFISHLIB_DEPS Qt5::Test)
set_target_properties(test_session_sensors PROPERTIES AUTOMOC ON)
add_test(NAME session_sensors COMMAND test_session_sensors)

# A head unit that vanishes without closing its TCP connection.
add_executable(test_tcptransport test_tcptransport.cpp)
target_link_libraries(test_tcptransport carfish::lib Qt5::Network Qt5::Test)
set_target_properties(test_tcptransport PROPERTIES AUTOMOC ON)
add_test(NAME tcptransport COMMAND test_tcptransport)

# The USB transport's last messages (named pipes stand in for the endpoints).
add_executable(test_usbffstransport test_usbffstransport.cpp)
target_link_libraries(test_usbffstransport carfish::lib Qt5::Test)
set_target_properties(test_usbffstransport PROPERTIES AUTOMOC ON)
add_test(NAME usbffstransport COMMAND test_usbffstransport)

# MirrorLink: the wire helpers, and a session against a scripted car on the
# loopback interface (test_mirrorlink_session.cpp).
foreach(name mirrorlink_vnc mirrorlink_upnp mirrorlink_session)
    add_executable(test_${name} test_${name}.cpp)
    target_link_libraries(test_${name} carfish::lib Qt5::Test)
    set_target_properties(test_${name} PROPERTIES AUTOMOC ON)
    add_test(NAME ${name} COMMAND test_${name})
endforeach()

if(CARFISHLIB_SYSTEM)
    add_executable(test_dhcp test_dhcp.cpp)
    target_link_libraries(test_dhcp carfish::system Qt5::Test)
    set_target_properties(test_dhcp PROPERTIES AUTOMOC ON)
    add_test(NAME dhcp COMMAND test_dhcp)

    # The wired bring-up's order of things (a car that never asks, staying the
    # accessory while the cable is in), on a directory of plain files.
    add_executable(test_usbgadget test_usbgadget.cpp)
    target_include_directories(test_usbgadget PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../src/system)
    target_link_libraries(test_usbgadget carfish::system Qt5::Test)
    set_target_properties(test_usbgadget PROPERTIES AUTOMOC ON)
    add_test(NAME usbgadget COMMAND test_usbgadget)
endif()

# Audio focus and the navigation voice, against the scripted car in headunit.h.
add_executable(test_session_guidance test_session_guidance.cpp headunit.h)
target_include_directories(test_session_guidance PRIVATE ${CARFISHLIB_PROTO_GEN})
target_link_libraries(test_session_guidance carfish::lib PkgConfig::CARFISHLIB_DEPS Qt5::Test)
set_target_properties(test_session_guidance PROPERTIES AUTOMOC ON)
add_test(NAME session_guidance COMMAND test_session_guidance)
