// ReShade's effects before the 2D (reshade_bridge.cpp).
#pragma once

namespace bozo::app
{
    // After the window exists (SDL has loaded opengl32, ReShade's when installed) and before its GL context: registers
    // with ReShade when it is in the process and hooks the renderer's present. Windows only; elsewhere nothing.
    void attachReshade();
    // Before the context goes.
    void detachReshade();
    // Registered with ReShade (attachReshade): its effects hook OpenGL's own swap, so the window keeps that one.
    bool reshadeAttached();
}
