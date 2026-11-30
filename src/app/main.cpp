/*
 * Tri_Player - Process entry point.
 *
 * Provides the executable's main() entry point and transfers control to the
 * application lifecycle implemented by app_run().
 *
 * Notes:
 * - Keep application initialization and runtime logic in app.cpp rather than
 *   expanding this thin entry point.
 */
#include "app.h"

int main()
{

    return app_run();
}
