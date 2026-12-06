cmake_minimum_required(VERSION 3.28...3.31)

# bootstrap.cmake читает имя/версию из buildspec до project и подключает платформенные модули.
# defaults ниже может загрузить/проверить SDK и собрать локальный OBS Development комплект:
# configure этого проекта не является чисто читающей операцией.
include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/bootstrap.cmake" NO_POLICY_SCOPE)
project(${_name} VERSION ${_version} LANGUAGES C CXX)

if(NOT WIN32 OR NOT CMAKE_SIZEOF_VOID_P EQUAL 8)
  message(FATAL_ERROR "Поддерживается сборка для Windows x64.")
endif()

option(ENABLE_FRONTEND_API "Использовать OBS Frontend API" ON)
option(ENABLE_QT "Использовать интерфейс Qt Widgets" ON)
if(NOT ENABLE_FRONTEND_API OR NOT ENABLE_QT)
  message(FATAL_ERROR "Для плагина необходимы OBS Frontend API и Qt Widgets.")
endif()

# Динамический CRT используется и в конфигурации с символами; отдельный отладочный CRT не выбран.
set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreadedDLL)
include(compilerconfig)
include(defaults)
include(helpers)

# Qt плагина берётся из закреплённого OBS SDK. EXACT относится к используемому Qt API/ABI;
# наличие найденных пакетов само по себе не подтверждает загрузку DLL настоящим OBS.
find_package(libobs REQUIRED)
find_package(obs-frontend-api REQUIRED)
find_package(Qt6 6.11.1 EXACT REQUIRED COMPONENTS Core Widgets Network)

# Общая логика зависит от абстракции Frontend и проверяется без загрузки модуля в настоящий OBS.
add_library(gost-restreamer-core STATIC)
target_sources(
  gost-restreamer-core
  PRIVATE
    src/core/state-store.cpp
    src/core/state-store.hpp
    src/core/dock-server-state.hpp
    src/core/stats-baseline.cpp
    src/core/stats-baseline.hpp
    src/core/plugin-lifecycle.cpp
    src/core/plugin-lifecycle.hpp
    src/core/settings-store.cpp
    src/core/settings-store.hpp
    src/core/chat-controller.cpp
    src/core/chat-controller.hpp
    src/core/chat-feed-controller.cpp
    src/core/chat-feed-controller.hpp
    src/core/chat-preferences-store.cpp
    src/core/chat-preferences-store.hpp
    src/core/log-sink.hpp
    src/core/configuration-state.hpp
    src/core/configuration-controller.cpp
    src/core/configuration-controller.hpp
    src/core/fallback-state.hpp
    src/core/fallback-controller.cpp
    src/core/fallback-controller.hpp
    src/core/connection-controller.cpp
    src/core/connection-controller.hpp
    src/core/operations-state.hpp
    src/core/restream-controller.cpp
    src/core/restream-controller.hpp
    src/core/output-operations.cpp
    src/core/output-operations.hpp
    src/api/models.hpp
    src/api/json-value.cpp
    src/api/json-value.hpp
    src/api/profile-rules.cpp
    src/api/profile-rules.hpp
    src/api/profile-arithmetic.cpp
    src/api/profile-arithmetic.hpp
    src/api/json-decoder.cpp
    src/api/json-decoder.hpp
    src/api/configuration-requests.hpp
    src/api/json-encoder.cpp
    src/api/json-encoder.hpp
    src/api/api-client.cpp
    src/api/api-client.hpp
    src/api/event-client.cpp
    src/api/event-client.hpp
    src/api/chat-target.cpp
    src/api/chat-target.hpp
    src/api/chat-dto.cpp
    src/api/chat-dto.hpp
    src/api/chat-event-client.cpp
    src/api/chat-event-client.hpp
    src/api/sse-parser.cpp
    src/api/sse-parser.hpp
    src/api/network-origin.hpp
    src/obs/frontend.hpp
    src/obs/obs-controller.cpp
    src/obs/obs-controller.hpp
    src/obs/obs-statistics.hpp
    src/obs/obs-stats-collector.cpp
    src/obs/obs-stats-collector.hpp
    src/ui/text-lookup.hpp
    src/ui/status-label.hpp
    src/ui/restream-dock.cpp
    src/ui/restream-dock.hpp
    src/ui/management-window.cpp
    src/ui/management-window.hpp
    src/ui/chat-page.cpp
    src/ui/chat-page.hpp
    src/ui/chat-overlay-window.cpp
    src/ui/chat-overlay-window.hpp
    src/ui/diagnostics-page.cpp
    src/ui/diagnostics-page.hpp
    src/ui/configuration-editor.cpp
    src/ui/configuration-editor.hpp
    src/ui/fallback-editor.cpp
    src/ui/fallback-editor.hpp
    src/ui/fallback-policy-editor.cpp
    src/ui/fallback-policy-editor.hpp
    src/ui/profile-editor.cpp
    src/ui/profile-editor.hpp
    src/ui/secret-field.cpp
    src/ui/secret-field.hpp
    src/ui/confirmation-dialog.hpp
    src/ui/operation-error-dialog.cpp
    src/ui/operation-error-dialog.hpp
    src/core/operation-failure.hpp
)
target_include_directories(gost-restreamer-core PUBLIC "${CMAKE_CURRENT_SOURCE_DIR}/src")
# Публичные заголовки core используют Qt и C++20, поэтому требования передаются тестам и модулю.
# AUTOMOC нужен QObject-классам; результат moc остаётся в каталоге сборки, не в исходных файлах.
target_compile_features(gost-restreamer-core PUBLIC cxx_std_20)
target_link_libraries(gost-restreamer-core PUBLIC Qt6::Core Qt6::Widgets Qt6::Network)
# Нативное окно использует композицию Windows, DIB и защиту принадлежащего плагину HWND.
target_link_libraries(gost-restreamer-core PRIVATE user32 gdi32 dwmapi)
set_target_properties(gost-restreamer-core PROPERTIES AUTOMOC ON CXX_EXTENSIONS OFF)

# Логотипы чата входят в DLL и в тесты отрисовки вместе с кодом ядра.
qt6_add_resources(
  gost-restreamer-core "gost_chat_provider_icons"
  PREFIX "/gost-restreamer/chat"
  BASE "src/ui/assets"
  FILES
    src/ui/assets/provider-youtube.png
    src/ui/assets/provider-twitch.png
    src/ui/assets/provider-vk-video-live.png
)

# Нативный адаптер и точки входа OBS остаются в загружаемом модуле, отдельно от тестируемого ядра.
add_library(${CMAKE_PROJECT_NAME} MODULE)

# Заголовок хранит отображаемую версию отдельно от числовой версии ресурсов Windows.
# gost_build_version_header указывает на общий для конфигураций файл в каталоге сборки.
set(gost_build_version_header "${CMAKE_CURRENT_BINARY_DIR}/generated/gost-build-version.hpp")
# Проверка HEAD выполняется при каждой сборке модуля, включая сборку без повторного configure.
# Скрипт меняет заголовок только при изменении версии, сохраняя обычную инкрементальную сборку.
add_custom_target(
  gost-restreamer-build-version
  COMMAND
    "${CMAKE_COMMAND}" "-DGOST_VERSION_SOURCE_DIR:PATH=${CMAKE_CURRENT_SOURCE_DIR}"
    "-DGOST_VERSION_BASE:STRING=${CMAKE_PROJECT_VERSION}" "-DGOST_VERSION_HEADER:FILEPATH=${gost_build_version_header}"
    -P "${CMAKE_CURRENT_SOURCE_DIR}/cmake/common/build-version.cmake"
  BYPRODUCTS "${gost_build_version_header}"
  COMMENT "Обновляем отображаемую версию GOST Restreamer"
  VERBATIM
)
add_dependencies(${CMAKE_PROJECT_NAME} gost-restreamer-build-version)
target_include_directories(${CMAKE_PROJECT_NAME} PRIVATE "${CMAKE_CURRENT_BINARY_DIR}/generated")
target_sources(${CMAKE_PROJECT_NAME} PRIVATE src/plugin-main.cpp src/obs/obs-frontend.cpp src/obs/obs-frontend.hpp)
target_compile_features(${CMAKE_PROJECT_NAME} PRIVATE cxx_std_20)
target_link_libraries(${CMAKE_PROJECT_NAME} PRIVATE gost-restreamer-core OBS::libobs OBS::obs-frontend-api Qt6::Network)
set_target_properties(
  ${CMAKE_PROJECT_NAME}
  PROPERTIES AUTOMOC ON AUTOUIC ON AUTORCC ON CXX_EXTENSIONS OFF
)
set_target_properties_plugin(${CMAKE_PROJECT_NAME} PROPERTIES OUTPUT_NAME ${_name})

include(CTest)
if(BUILD_TESTING)
  # Qt Test отсутствует в OBS SDK: подключается отдельный закреплённый комплект той же версии.
  # Он нужен только тестовым целям и процессам, не становясь зависимостью устанавливаемого модуля.
  include("${CMAKE_CURRENT_SOURCE_DIR}/cmake/windows/qttest.cmake")
  find_package(Qt6 6.11.1 EXACT REQUIRED COMPONENTS Test)
  add_subdirectory(tests)
endif()
