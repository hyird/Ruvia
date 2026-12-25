add_library(ruvia-web STATIC)

ruvia_configure_library(ruvia-web web)

ruvia_install_component(ruvia-web web)
include("${PROJECT_SOURCE_DIR}/cmake/ruvia_link_controllers.cmake")
