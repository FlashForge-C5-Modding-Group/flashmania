# CMake toolchain for the Creator 5 (Ingenic X2600): Ingenic's xburst2 toolchain,
# with libraries only from build.sh's prefix (C5_PREFIX).
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR mips)
set(TOOLCHAIN $ENV{INGENIC_TOOLCHAIN})
set(CMAKE_C_COMPILER ${TOOLCHAIN}/bin/mips-xburst2-linux-gnu-gcc)
set(CMAKE_CXX_COMPILER ${TOOLCHAIN}/bin/mips-xburst2-linux-gnu-g++)
set(CMAKE_FIND_ROOT_PATH ${TOOLCHAIN}/sysroot $ENV{C5_PREFIX})
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)
