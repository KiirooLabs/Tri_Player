/*
 * app/app.h - Application lifecycle and top-level subsystem coordinator.
 *
 * DESIGN / WHY THIS BOUNDARY EXISTS
 * ---------------------------------
 * The executable entry point should not know how to construct GLFW, Dear ImGui,
 * libmpv, OpenXR, BLE devices, the Browser process, or their worker threads. Those
 * systems have ordering dependencies, so this header exposes one deliberately
 * small entry point instead of letting main() initialize each subsystem itself.
 * Keeping the order in app.cpp gives startup and shutdown one owner and prevents
 * different callers from accidentally creating partially initialized app states.
 *
 * PUBLIC FUNCTION
 * --------------
 * app_run()
 *   Creates the desktop window and graphics context, initializes shared UI and
 *   diagnostics, then starts the device, live-input, media, and script subsystems.
 *   It owns the main frame loop: browser texture upload, VR panel rendering,
 *   desktop UI, OpenXR video submission, ImGui rendering, and buffer swapping.
 *   On exit it runs the coordinated teardown path and returns a process result.
 *
 * IMPORTANT LIFETIME RULES
 * -----------------------
 * - app_run() is the application lifetime; do not start a second instance of the
 *   app loop or independently tear down subsystems from a UI callback.
 * - The GLFW/OpenGL-context thread owns rendering and GPU resource work. Worker
 *   threads must publish data for that thread rather than issuing GL calls.
 * - Startup order is intentional: shared logging is initialized before worker
 *   subsystems, and dependent workers are stopped before the resources they use.
 */
#ifndef TRI_PLAYER_APP_H
#define TRI_PLAYER_APP_H

int app_run(void);

#endif
