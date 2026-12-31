#ifndef DESKTOP_LINK_H
#define DESKTOP_LINK_H

#include <cstdint>
#include <string>
#include <vector>

/**
 * @brief Connections to programs outside of the game: the web browser, its
 * downloads folder, and Steam.
 */
namespace DesktopLink {
/** @brief A zip file in the downloads folder of the user. */
struct Archive {
  std::string sName;
  std::uint64_t iSize = 0;
  /** @brief When it was last written, in seconds. Only good for comparing. */
  std::int64_t iTime = 0;
};

/** @brief The virtual folder that shows the user's downloads, read only. */
extern const char* const DOWNLOADS_MOUNT;

/** @brief The time now, on the same clock as Archive::iTime. */
std::int64_t Now();

/**
 * @brief Finds the zip files in the user's downloads folder.
 * Unfinished downloads of the common browsers are left out. */
void ListArchives(std::vector<Archive>& vOut);

/**
 * @brief The site that a downloaded file came from, such as "example.com".
 * Empty if that isn't known. */
std::string GetArchiveSite(const std::string& sName);

/**
 * @brief Opens a page in the default web browser.
 * Only for sites that the game itself may connect to. */
bool OpenWebPage(const std::string& sUrl);

/**
 * @brief Steam switches a controller to its desktop layout when the game loses
 * focus, and then the controller is gone. While the game runs, ask Steam to
 * keep the layout of the game. Does nothing if Steam didn't start the game.
 * Call regularly; it follows the BackgroundControllerInput preference. */
void UpdateSteamLayout();

/** @brief Let Steam choose layouts by itself again. */
void ReleaseSteamLayout();
}  // namespace DesktopLink

#endif
