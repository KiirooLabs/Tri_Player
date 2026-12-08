/*
 * Tri_Player - Process entry point.
 *
 * Provides the platform-appropriate executable entry point and transfers
 * control to the application lifecycle implemented by app_run().
 *
 * Notes:
 * - Keep application initialization and runtime logic in app.cpp rather than
 *   expanding this thin entry point.
 */
#include "app.h"

#ifdef _WIN32
#include <windows.h>
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int)
#else
int main()
#endif
{
    return app_run();
}
