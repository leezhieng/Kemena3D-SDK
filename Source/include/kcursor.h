/**
 * @file kcursor.h
 * @brief Native OS cursor registry and switcher.
 *
 * Cursors are rendered by the operating system (through SDL's native cursor
 * API), not by the engine, so they are always in real time and pixel accurate.
 *
 * Cursors are registered by name with one file per supported platform
 * (windows / mac / linux / android / ios). Scripts and logic graphs select the
 * active cursor by name with kCursor::set("name") (exposed to AngelScript as
 * setCursor("name"), logic graph node "Set Cursor").
 */

#ifndef KCURSOR_H
#define KCURSOR_H

#include "kexport.h"
#include "kdatatype.h"

namespace kemena
{
    /**
     * @brief Process-wide native OS cursor registry.
     *
     * All methods are static; state lives in the SDK. Relative cursor paths are
     * resolved against the base path set with setBasePath() first (the project
     * Assets folder in the editor) and then through kFileSystem (the data root /
     * .pak package in exported games).
     */
    class KEMENA3D_API kCursor
    {
    public:
        /** @brief Platform slot indices used by define(). */
        enum Platform
        {
            PLATFORM_WINDOWS = 0,
            PLATFORM_MAC     = 1,
            PLATFORM_LINUX   = 2,
            PLATFORM_ANDROID = 3,
            PLATFORM_IOS     = 4,
            PLATFORM_COUNT   = 5
        };

        /** @brief Removes all cursor definitions and releases cached cursors. */
        static void clear();

        /** @brief Sets the directory used to resolve relative cursor file paths. */
        static void setBasePath(const kString &basePath);

        /**
         * @brief Registers (or replaces) a named cursor with its per-platform files.
         *
         * Paths may be relative to the base path / assets root, or absolute.
         */
        static void define(const kString &name,
                           const kString &windowsFile,
                           const kString &macFile,
                           const kString &linuxFile,
                           const kString &androidFile,
                           const kString &iosFile);

        /**
         * @brief Activates the named cursor for the current platform.
         * @return true when the cursor was found, loaded and applied natively.
         */
        static bool set(const kString &name);

        /** @brief Restores the operating system's default arrow cursor. */
        static void reset();

        /** @brief True when @p name is registered. */
        static bool has(const kString &name);

        /** @brief True while a custom native cursor is active. */
        static bool isCustomActive();

        /** @brief Name of the currently active custom cursor ("" when none). */
        static kString getActiveName();

        /** @brief Current platform slot index (PLATFORM_*). */
        static int platformIndex();

        /** @brief Current platform key ("windows", "mac", "linux", "android", "ios"). */
        static const char *platformKey();

        /** @brief Releases every cached cursor and clears all state. */
        static void shutdown();
    };
}

#endif // KCURSOR_H
