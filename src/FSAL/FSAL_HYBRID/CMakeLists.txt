# SPDX-License-Identifier: LGPL-3.0-or-later
#-------------------------------------------------------------------------------
#
# Copyright contributors to the Ganesha project
#
# This program is free software; you can redistribute it and/or
# modify it under the terms of the GNU Lesser General Public
# License as published by the Free Software Foundation; either
# version 3 of the License, or (at your option) any later version.
#
#-------------------------------------------------------------------------------

add_definitions(
  -D_FILE_OFFSET_BITS=64
)

SET(fsalhybrid_LIB_SRCS
  main.c
  export.c
  handle.c
  internal.c
  stub.c
  copy_up.c
  internal.h
)

message("FSAL_HYBRID: CEPHFS_INCLUDE_DIR ${CEPHFS_INCLUDE_DIR}")
message("FSAL_HYBRID: RGW_INCLUDE_DIR ${RGW_INCLUDE_DIR}")
include_directories(${CEPHFS_INCLUDE_DIR} ${RGW_INCLUDE_DIR})

add_library(fsalhybrid MODULE ${fsalhybrid_LIB_SRCS})
add_sanitizers(fsalhybrid)

target_link_libraries(fsalhybrid
  ganesha_nfsd
  ${CEPHFS_LIBRARIES}
  ${RGW_LIBRARIES}
  ${SYSTEM_LIBRARIES}
  ${LDFLAG_DISALLOW_UNDEF}
)

set_target_properties(fsalhybrid PROPERTIES VERSION 4.2.0 SOVERSION 4)
install(TARGETS fsalhybrid COMPONENT fsal DESTINATION ${FSAL_DESTINATION})
