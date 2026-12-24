add_library(ruvia-http STATIC)

ruvia_configure_library(ruvia-http http)
target_include_directories(ruvia-http PRIVATE
    "${PROJECT_SOURCE_DIR}/internal/common"
    "${PROJECT_SOURCE_DIR}/internal/http"
)

ruvia_install_component(ruvia-http http)
