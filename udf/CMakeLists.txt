cmake_minimum_required(VERSION 3.14)

project(udf-uefi)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /ENTRY:efi_main")
    add_compile_options("/GS-")
else()
    add_compile_options(-fno-stack-check -fno-stack-protector -mno-stack-arg-probe)
endif()

include_directories(/usr/include/efi)
include_directories(C:/Users/Administrator/AppData/Local/Temp/qbuild/gnu-efi/gnu-efi-master/inc)
include_directories(C:/Users/Administrator/AppData/Local/Temp/qbuild/gnu-efi/gnu-efi-master/inc/x86_64)
if (${CMAKE_SYSTEM_PROCESSOR} STREQUAL "AMD64" OR ${CMAKE_SYSTEM_PROCESSOR} STREQUAL "x86_64")
    include_directories(/usr/include/efi/x86_64)
elseif (${CMAKE_SYSTEM_PROCESSOR} STREQUAL "X86")
    include_directories(/usr/include/efi/ia32)
endif()

set(SRC_FILES src/udf.cpp
    src/misc.cpp)

add_executable(udf ${SRC_FILES})

target_include_directories(udf PRIVATE
    "C:/Users/Administrator/AppData/Local/Temp/qbuild/gnu-efi/gnu-efi-master/inc"
    "C:/Users/Administrator/AppData/Local/Temp/qbuild/gnu-efi/gnu-efi-master/inc/x86_64"
)

set_target_properties(udf PROPERTIES SUFFIX ".efi")

if(${CMAKE_C_COMPILER_ID} STREQUAL "GNU" OR ${CMAKE_C_COMPILER_ID} STREQUAL "Clang")
    target_compile_options(udf PRIVATE "-ffreestanding")
    target_compile_options(udf PRIVATE "-fno-stack-protector")
    target_compile_options(udf PRIVATE "-fno-stack-check")
    target_compile_options(udf PRIVATE "-mno-stack-arg-probe")

    target_link_options(udf PRIVATE "-nostartfiles")
    target_link_options(udf PRIVATE "-shared")

    if(${CMAKE_C_COMPILER_ID} STREQUAL "Clang")
        target_link_options(udf PRIVATE "-Wl,--subsystem,efi_boot_service_driver")
    else()
        target_link_options(udf PRIVATE "-Wl,--subsystem,11")
    endif()

    if (${CMAKE_SYSTEM_PROCESSOR} STREQUAL "X86")
        target_link_options(udf PRIVATE "-e_efi_main")
    else()
        target_link_options(udf PRIVATE "-Wl,-e,efi_main")
    endif()
elseif(MSVC)
    target_link_options(udf PRIVATE "/SUBSYSTEM:EFI_BOOT_SERVICE_DRIVER")
endif()

target_compile_options(udf PRIVATE
     $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>,$<CXX_COMPILER_ID:GNU>>:
          -Wall -Wextra -Wno-address-of-packed-member -Werror=pointer-arith -fno-exceptions>
     $<$<CXX_COMPILER_ID:MSVC>:
          /W4 /Oi->)

