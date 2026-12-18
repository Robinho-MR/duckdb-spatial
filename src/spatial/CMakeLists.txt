add_subdirectory(util)
add_subdirectory(modules)
add_subdirectory(geometry)
add_subdirectory(compat)
# Not ported yet: the R-tree index (index/) and the spatial join (operators/)

set(EXTENSION_SOURCES
    ${EXTENSION_SOURCES} ${CMAKE_CURRENT_SOURCE_DIR}/spatial_extension.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/spatial_types.cpp ${CMAKE_CURRENT_SOURCE_DIR}/spatial_settings.cpp
    PARENT_SCOPE)
