# Find the system's AppIndicator (StatusNotifierItem) library:
# Ayatana AppIndicator, or Canonical libappindicator (RHEL/Rocky Linux 8)
#
#  APPINDICATOR_CFLAGS(_OTHER) - compiler flags
#  APPINDICATOR_LIBRARIES      - List of libraries when using AppIndicator
#  APPINDICATOR_LIBRARY_DIRS   - where to find them
#  APPINDICATOR_DEFINITIONS    - USE_APPINDICATOR [USE_AYATANA_APPINDICATOR]
#  APPINDICATOR_FOUND          - True if AppIndicator found

if(NOT WIN32)
  find_package(PkgConfig QUIET)
  pkg_check_modules(APPINDICATOR QUIET ayatana-appindicator3-0.1)
  if(APPINDICATOR_FOUND)
    set(APPINDICATOR_DEFINITIONS USE_APPINDICATOR USE_AYATANA_APPINDICATOR)
  else()
    pkg_check_modules(APPINDICATOR QUIET appindicator3-0.1)
    if(APPINDICATOR_FOUND)
      set(APPINDICATOR_DEFINITIONS USE_APPINDICATOR)
    endif()
  endif()
endif()

include(FindPackageHandleStandardArgs)
find_package_handle_standard_args(APPINDICATOR DEFAULT_MSG
    APPINDICATOR_LIBRARIES APPINDICATOR_DEFINITIONS)

mark_as_advanced( APPINDICATOR_LIBRARIES APPINDICATOR_CFLAGS
    APPINDICATOR_CFLAGS_OTHER APPINDICATOR_DEFINITIONS )
