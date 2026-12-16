add_executable(carfish-minimal-mirrorlink main.cpp)
target_link_libraries(carfish-minimal-mirrorlink carfish::lib)
if(CARFISHLIB_SYSTEM)
    # --network: address + DHCP on an existing interface, for tests without a car.
    target_link_libraries(carfish-minimal-mirrorlink carfish::system)
    target_compile_definitions(carfish-minimal-mirrorlink PRIVATE WITH_CARFISH_SYSTEM)
endif()
set_target_properties(carfish-minimal-mirrorlink PROPERTIES AUTOMOC ON)
