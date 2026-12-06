# Minimal QPL finder. Set QPL_ROOT when the installation is not on the default path.
find_path(QPL_INCLUDE_DIR
  NAMES qpl/qpl.h
  HINTS ${QPL_ROOT} ENV QPL_ROOT
  PATH_SUFFIXES include)

find_library(QPL_LIBRARY
  NAMES qpl
  HINTS ${QPL_ROOT} ENV QPL_ROOT
  PATH_SUFFIXES lib lib64)

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(QPL REQUIRED_VARS QPL_INCLUDE_DIR QPL_LIBRARY)

if(QPL_FOUND AND NOT TARGET QPL::qpl)
  add_library(QPL::qpl UNKNOWN IMPORTED)
  set_target_properties(QPL::qpl PROPERTIES
    IMPORTED_LOCATION "${QPL_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${QPL_INCLUDE_DIR}")
endif()
