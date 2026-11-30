cmake_minimum_required(VERSION 3.14)

project(refs-uefi)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

if(MSVC)
    set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /ENTRY:efi_main")
    add_compile_options("/GS-")
else()
    add_compile_options(-fno-stack-check -fno-stack-protector -mno-stack-arg-probe)
endif()

include_directories(C:/Users/Administrator/AppData/Local/Temp/qbuild/gnu-efi/gnu-efi-master/inc)
include_directories(C:/Users/Administrator/AppData/Local/Temp/qbuild/gnu-efi/gnu-efi-master/inc/x86_64)

set(SRC_FILES src/refs.cpp
    src/misc.cpp)

add_executable(refs ${SRC_FILES})

target_include_directories(refs PRIVATE
    "C:/Users/Administrator/AppData/Local/Temp/qbuild/gnu-efi/gnu-efi-master/inc"
    "C:/Users/Administrator/AppData/Local/Temp/qbuild/gnu-efi/gnu-efi-master/inc/x86_64"
)

set_target_properties(refs PROPERTIES SUFFIX ".efi")

if(${CMAKE_C_COMPILER_ID} STREQUAL "GNU" OR ${CMAKE_C_COMPILER_ID} STREQUAL "Clang")
    target_compile_options(refs PRIVATE "-ffreestanding")
    target_compile_options(refs PRIVATE "-fno-stack-protector")
    target_compile_options(refs PRIVATE "-fno-stack-check")
    target_compile_options(refs PRIVATE "-mno-stack-arg-probe")

    target_link_options(refs PRIVATE "-nostartfiles")
    target_link_options(refs PRIVATE "-shared")

    if(${CMAKE_C_COMPILER_ID} STREQUAL "Clang")
        target_link_options(refs PRIVATE "-Wl,--subsystem,efi_boot_service_driver")
    else()
        target_link_options(refs PRIVATE "-Wl,--subsystem,11")
    endif()

    if (${CMAKE_SYSTEM_PROCESSOR} STREQUAL "X86")
        target_link_options(refs PRIVATE "-e_efi_main")
    else()
        target_link_options(refs PRIVATE "-Wl,-e,efi_main")
    endif()
elseif(MSVC)
    target_link_options(refs PRIVATE "/SUBSYSTEM:EFI_BOOT_SERVICE_DRIVER")
endif()

target_compile_options(refs PRIVATE
     $<$<OR:$<CXX_COMPILER_ID:Clang>,$<CXX_COMPILER_ID:AppleClang>,$<CXX_COMPILER_ID:GNU>>:
          -Wall -Wextra -Wno-address-of-packed-member -Werror=pointer-arith -fno-exceptions>
     $<$<CXX_COMPILER_ID:MSVC>:
          /W4 /Oi->)
