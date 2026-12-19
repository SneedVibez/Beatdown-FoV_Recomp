# The PS1 target (docs/ps1-target.md). bozo_ps1: the runtime a PS1 port's lifted code links (no SDL3, headless runs);
# bozo_ps1_app (with BOZO_APP): the game in BozoEngine's window.
add_library(bozo_ps1 STATIC
  runtime.cpp
  gte.cpp
  libcd.cpp
  libpress.cpp
  libgpu.cpp
  libspu.cpp
  memcard.cpp
  disc.cpp
  soft_gpu.cpp
  scene.cpp
)
target_include_directories(bozo_ps1 PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(bozo_ps1 PUBLIC bozo_audio) # the native mixer libspu plays on
# The renderer's draw types (bozo/render/renderer.h) for the GL picture's recorder (bozo_render has no SDL3: headless
# hosts link it too).
target_link_libraries(bozo_ps1 PUBLIC bozo_render)
target_compile_options(bozo_ps1 PRIVATE -Wall -Wextra -fno-strict-aliasing -fwrapv)

if(BOZO_APP)
  add_library(bozo_ps1_app STATIC window.cpp)
  target_link_libraries(bozo_ps1_app PUBLIC bozo_ps1 bozo_app)
  target_compile_options(bozo_ps1_app PRIVATE -Wall -Wextra)
endif()
