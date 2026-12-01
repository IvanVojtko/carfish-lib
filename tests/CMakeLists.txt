find_package(Qt5 REQUIRED COMPONENTS Test)

add_executable(test_framer test_framer.cpp)
target_link_libraries(test_framer carfish::lib Qt5::Test)
set_target_properties(test_framer PROPERTIES AUTOMOC ON)
add_test(NAME framer COMMAND test_framer)

# Session tests against the scripted head unit in headunit.h (needs the
# openssl tool at run time for a throwaway certificate).
add_executable(test_session_audio test_session_audio.cpp headunit.h)
target_link_libraries(test_session_audio carfish::lib Qt5::Test PkgConfig::CARFISHLIB_DEPS)
target_include_directories(test_session_audio PRIVATE ${CARFISHLIB_PROTO_GEN})
set_target_properties(test_session_audio PROPERTIES AUTOMOC ON)
add_test(NAME session_audio COMMAND test_session_audio)
