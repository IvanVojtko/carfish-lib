add_executable(carfish-minimal-phone main.cpp)
target_link_libraries(carfish-minimal-phone carfish::lib)
set_target_properties(carfish-minimal-phone PROPERTIES AUTOMOC ON)
