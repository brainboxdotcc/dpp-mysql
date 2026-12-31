cmake_minimum_required(VERSION 3.16)
project(dpp-mysql VERSION 3.0.0 LANGUAGES CXX)

find_package(OpenSSL REQUIRED COMPONENTS Crypto)

add_library(dpp-mysql
	src/config.cpp
	src/database.cpp
	src/mysql_wire.cpp
	src/mysql_wire_codec.cpp
)

add_library(dpp-mysql::dpp-mysql ALIAS dpp-mysql)

target_compile_features(dpp-mysql PUBLIC cxx_std_20)
target_include_directories(dpp-mysql PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/include")

if(TARGET dpp::dpp)
	target_link_libraries(dpp-mysql PUBLIC dpp::dpp)
else()
	target_link_libraries(dpp-mysql PUBLIC dpp)
endif()

target_link_libraries(dpp-mysql PRIVATE OpenSSL::Crypto)

add_library(dpp-mysql-query-builder-tests OBJECT EXCLUDE_FROM_ALL tests/query_builder_tests.cpp)
target_link_libraries(dpp-mysql-query-builder-tests PRIVATE dpp-mysql)
