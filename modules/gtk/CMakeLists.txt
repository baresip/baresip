project(gtk)

find_package(GTK3)

if(NOT GTK3_FOUND)
  return()
endif()

list(APPEND MODULES_DETECTED ${PROJECT_NAME})
set(MODULES_DETECTED ${MODULES_DETECTED} PARENT_SCOPE)

set(SRCS gtk_mod.c call_window.c dial_dialog.c transfer_dialog.c uri_entry.c)

# Optional StatusNotifierItem tray icon (gtk_use_status_icon)
option(USE_APPINDICATOR
    "gtk: StatusNotifierItem tray icon via AppIndicator" ON)
if(USE_APPINDICATOR)
  find_package(APPINDICATOR QUIET)
endif()

if(STATIC)
    add_library(${PROJECT_NAME} OBJECT ${SRCS})
else()
    add_library(${PROJECT_NAME} MODULE ${SRCS})
endif()

add_definitions(${GTK3_CFLAGS} ${GTK3_CFLAGS_OTHER})
target_link_directories(${PROJECT_NAME} PRIVATE ${GTK3_LIBRARY_DIRS})
target_link_libraries(${PROJECT_NAME} PRIVATE ${GTK3_LIBRARIES})

if(APPINDICATOR_FOUND)
  message(STATUS "gtk: tray icon via ${APPINDICATOR_MODULE_NAME}")
  target_compile_definitions(${PROJECT_NAME} PRIVATE
    ${APPINDICATOR_DEFINITIONS})
  target_compile_options(${PROJECT_NAME} PRIVATE
    ${APPINDICATOR_CFLAGS} ${APPINDICATOR_CFLAGS_OTHER})
  target_link_directories(${PROJECT_NAME} PRIVATE ${APPINDICATOR_LIBRARY_DIRS})
  target_link_libraries(${PROJECT_NAME} PRIVATE ${APPINDICATOR_LIBRARIES})
else()
  message(STATUS "gtk: tray icon via GtkStatusIcon (XEmbed)")
endif()

target_compile_options(${PROJECT_NAME} PRIVATE
    -Wno-strict-prototypes
    -Wno-deprecated-declarations
)
