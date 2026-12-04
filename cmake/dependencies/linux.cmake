# linux specific dependencies

include("${CMAKE_MODULE_PATH}/dependencies/glad.cmake")

if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND SUNSHINE_ENABLE_CONSOLE)
    find_package(ALSA REQUIRED)
    pkg_check_modules(AVAHI_CORE REQUIRED IMPORTED_TARGET avahi-core)
    # The bundled FFmpeg omits the MJPEG decoder. Use the system JPEG decoder for V4L2.
    find_package(JPEG REQUIRED)
    list(APPEND PLATFORM_LIBRARIES ALSA::ALSA JPEG::JPEG PkgConfig::AVAHI_CORE)
    include("${CMAKE_MODULE_PATH}/dependencies/chiaki.cmake")
    pkg_check_modules(OPENH264 REQUIRED IMPORTED_TARGET openh264)
    pkg_check_modules(DE265 REQUIRED IMPORTED_TARGET libde265)
    list(APPEND PLATFORM_LIBRARIES PkgConfig::OPENH264 PkgConfig::DE265)
endif()
