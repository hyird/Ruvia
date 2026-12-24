add_library(ruvia-web STATIC)

ruvia_configure_library(ruvia-web web)
target_include_directories(ruvia-web PRIVATE
    "${PROJECT_SOURCE_DIR}/internal/common"
    "${PROJECT_SOURCE_DIR}/internal/core"
    "${PROJECT_SOURCE_DIR}/internal/http"
    "${PROJECT_SOURCE_DIR}/internal/web"
)

ruvia_install_component(ruvia-web web)
include("${PROJECT_SOURCE_DIR}/cmake/ruvia_link_controllers.cmake")
