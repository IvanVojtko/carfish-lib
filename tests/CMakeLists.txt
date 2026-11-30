find_package(Qt5 REQUIRED COMPONENTS Test)

add_executable(test_framer test_framer.cpp)
target_link_libraries(test_framer carfish::lib Qt5::Test)
set_target_properties(test_framer PROPERTIES AUTOMOC ON)
add_test(NAME framer COMMAND test_framer)

add_executable(test_credentials test_credentials.cpp)
target_link_libraries(test_credentials carfish::lib Qt5::Test PkgConfig::CARFISHLIB_DEPS)
set_target_properties(test_credentials PROPERTIES AUTOMOC ON)
add_test(NAME credentials COMMAND test_credentials)
