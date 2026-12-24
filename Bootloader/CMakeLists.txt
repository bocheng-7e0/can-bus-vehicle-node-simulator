cmake_minimum_required(VERSION 3.22)

#
# This file is generated only once,
# and is not re-generated if converter is called multiple times.
#
# User is free to modify the file as much as necessary
#

# Setup compiler settings
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
set(CMAKE_C_EXTENSIONS ON)


# Define the build type
if(NOT CMAKE_BUILD_TYPE)
    set(CMAKE_BUILD_TYPE "Debug")
endif()

# Set the project name
set(CMAKE_PROJECT_NAME Bootloader)

# Enable compile command to ease indexing with e.g. clangd
set(CMAKE_EXPORT_COMPILE_COMMANDS TRUE)

# Core project settings
project(${CMAKE_PROJECT_NAME})
message("Build type: " ${CMAKE_BUILD_TYPE})

# Enable CMake support for ASM and C languages
enable_language(C ASM)

# Create an executable object type
add_executable(${CMAKE_PROJECT_NAME}
    Core/Inc/bsp_CAN.h
    Core/Inc/boot_common.h
    Core/Inc/isotp.h
    Core/Inc/UDS_core.h
    Core/Inc/uds_services.h
    Core/Inc/uds_did.h
    Core/Inc/bsp_flash.h
    Core/Inc/bsp_w25q64.h
    Core/Inc/bsp_ext_flash_ab.h
    Core/Inc/boot_ab.h
    Core/Inc/usart.h
    Core/Inc/boot.h)

# Add STM32CubeMX generated sources
add_subdirectory(cmake/stm32cubemx)

# Link directories setup
target_link_directories(${CMAKE_PROJECT_NAME} PRIVATE
    # Add user defined library search paths
)

# Add sources to executable
target_sources(${CMAKE_PROJECT_NAME} PRIVATE
    # Add user sources here
    ${CMAKE_CURRENT_SOURCE_DIR}/Core/Src/bsp_CAN.c
    ${CMAKE_CURRENT_SOURCE_DIR}/Core/Src/bsp_iwdg.c
    ${CMAKE_CURRENT_SOURCE_DIR}/Core/Src/isotp.c
    ${CMAKE_CURRENT_SOURCE_DIR}/Core/Src/UDS_core.c
    ${CMAKE_CURRENT_SOURCE_DIR}/Core/Src/uds_services.c
    ${CMAKE_CURRENT_SOURCE_DIR}/Core/Src/uds_did.c
    ${CMAKE_CURRENT_SOURCE_DIR}/Core/Src/bsp_flash.c
    ${CMAKE_CURRENT_SOURCE_DIR}/Core/Src/bsp_w25q64.c
    ${CMAKE_CURRENT_SOURCE_DIR}/Core/Src/bsp_ext_flash_ab.c
    ${CMAKE_CURRENT_SOURCE_DIR}/Core/Src/boot_ab.c
    ${CMAKE_CURRENT_SOURCE_DIR}/Core/Src/boot_log.c
    ${CMAKE_CURRENT_SOURCE_DIR}/Core/Src/boot.c
)

# Add include paths
target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE
    # Add user defined include paths
)

# Remove wrong libob.a library dependency when using cpp files
list(REMOVE_ITEM CMAKE_C_IMPLICIT_LINK_LIBRARIES ob)

# Add linked libraries
target_link_libraries(${CMAKE_PROJECT_NAME}
    stm32cubemx

    # Add user defined libraries
)
