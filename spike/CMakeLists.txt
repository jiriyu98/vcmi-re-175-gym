add_library(vcmi_battle_gym STATIC BattleGymRuntime.cpp)
add_library(vcmi::battle_gym ALIAS vcmi_battle_gym)
set_target_properties(vcmi_battle_gym PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(vcmi_battle_gym PUBLIC vcmiservercommon vcmi)
target_include_directories(vcmi_battle_gym PUBLIC
	${CMAKE_CURRENT_SOURCE_DIR}
	${CMAKE_CURRENT_SOURCE_DIR}/../upstream/vcmi
	${CMAKE_CURRENT_SOURCE_DIR}/../upstream/vcmi/lib
	${CMAKE_CURRENT_SOURCE_DIR}/../upstream/vcmi/server
)

# The native spike uses an instrumented translation-unit set so inline
# observation definitions stay ODR-consistent without adding profiling work to
# the Python/runtime library.
add_library(vcmi_battle_gym_profile STATIC BattleGymRuntime.cpp)
set_target_properties(vcmi_battle_gym_profile PROPERTIES POSITION_INDEPENDENT_CODE ON)
target_link_libraries(vcmi_battle_gym_profile PUBLIC vcmiservercommon vcmi)
target_include_directories(vcmi_battle_gym_profile PUBLIC
	${CMAKE_CURRENT_SOURCE_DIR}/../upstream/vcmi
	${CMAKE_CURRENT_SOURCE_DIR}/../upstream/vcmi/lib
	${CMAKE_CURRENT_SOURCE_DIR}/../upstream/vcmi/server
)
target_compile_definitions(vcmi_battle_gym_profile PUBLIC VCMI_GYM_PROFILE_OBSERVATION)

add_executable(vcmi_175_battle_spike main.cpp)
target_link_libraries(vcmi_175_battle_spike PRIVATE vcmi_battle_gym_profile)

# A downstream-style C++ consumer links only the public Gym target. Keep this
# smoke executable independent of the instrumented spike implementation.
add_executable(vcmi_175_battle_cpp_api_smoke cpp_api_smoke.cpp)
target_link_libraries(vcmi_175_battle_cpp_api_smoke PRIVATE vcmi::battle_gym)

add_executable(vcmi_175_battle_thread_spike thread_main.cpp)
target_link_libraries(vcmi_175_battle_thread_spike PRIVATE vcmi_battle_gym)

foreach(gym_spike_target vcmi_175_battle_spike vcmi_175_battle_thread_spike vcmi_175_battle_cpp_api_smoke)
	if(TARGET vcmiLua)
		add_dependencies(${gym_spike_target} vcmiLua)
	endif()
	if(TARGET vcmiERM)
		add_dependencies(${gym_spike_target} vcmiERM)
	endif()
endforeach()

option(VCMI_GYM_BUILD_PYTHON "Build the Gymnasium Python binding" OFF)
if(VCMI_GYM_BUILD_PYTHON)
	find_package(Python3 COMPONENTS Interpreter Development.Module REQUIRED)
	if(NOT pybind11_DIR)
		execute_process(
			COMMAND "${Python3_EXECUTABLE}" -m pybind11 --cmakedir
			OUTPUT_VARIABLE pybind11_DIR
			OUTPUT_STRIP_TRAILING_WHITESPACE
			RESULT_VARIABLE PYBIND11_CMAKEDIR_RESULT
		)
		if(NOT PYBIND11_CMAKEDIR_RESULT EQUAL 0)
			message(FATAL_ERROR "Install pybind11 into the selected Python environment")
		endif()
	endif()
	find_package(pybind11 CONFIG REQUIRED)
	pybind11_add_module(_core python.cpp)
	target_link_libraries(_core PRIVATE vcmi_battle_gym)
	set(PYTHON_PACKAGE_DIR "${CMAKE_BINARY_DIR}/python/vcmi_battle_gym")
	set_target_properties(_core PROPERTIES LIBRARY_OUTPUT_DIRECTORY "${PYTHON_PACKAGE_DIR}")
	file(MAKE_DIRECTORY "${PYTHON_PACKAGE_DIR}")
	configure_file("${CMAKE_CURRENT_SOURCE_DIR}/../python/vcmi_battle_gym/__init__.py" "${PYTHON_PACKAGE_DIR}/__init__.py" COPYONLY)
	configure_file("${CMAKE_CURRENT_SOURCE_DIR}/../python/vcmi_battle_gym/env.py" "${PYTHON_PACKAGE_DIR}/env.py" COPYONLY)
	configure_file("${CMAKE_CURRENT_SOURCE_DIR}/../python/vcmi_battle_gym/vector_env.py" "${PYTHON_PACKAGE_DIR}/vector_env.py" COPYONLY)
endif()
