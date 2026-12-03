# Distributed under the OSI-approved BSD 3-Clause License.  See accompanying
# file Copyright.txt or https://cmake.org/licensing for details.

cmake_minimum_required(VERSION 3.5)

file(MAKE_DIRECTORY
  "C:/Users/dandi/esp/v5.2.1/esp-idf/components/bootloader/subproject"
  "C:/Code/ESP32/epaper-stock-ticker/build/bootloader"
  "C:/Code/ESP32/epaper-stock-ticker/build/bootloader-prefix"
  "C:/Code/ESP32/epaper-stock-ticker/build/bootloader-prefix/tmp"
  "C:/Code/ESP32/epaper-stock-ticker/build/bootloader-prefix/src/bootloader-stamp"
  "C:/Code/ESP32/epaper-stock-ticker/build/bootloader-prefix/src"
  "C:/Code/ESP32/epaper-stock-ticker/build/bootloader-prefix/src/bootloader-stamp"
)

set(configSubDirs )
foreach(subDir IN LISTS configSubDirs)
    file(MAKE_DIRECTORY "C:/Code/ESP32/epaper-stock-ticker/build/bootloader-prefix/src/bootloader-stamp/${subDir}")
endforeach()
if(cfgdir)
  file(MAKE_DIRECTORY "C:/Code/ESP32/epaper-stock-ticker/build/bootloader-prefix/src/bootloader-stamp${cfgdir}") # cfgdir has leading slash
endif()
