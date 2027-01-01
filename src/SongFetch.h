#ifndef SONG_FETCH_H
#define SONG_FETCH_H

#include <string>

/**
 * @brief Gets one song out of a pack on a site, without the rest of the pack.
 *
 * A zip file ends with a list of its contents. If the site can send parts of a
 * file, reading that list and then only the parts that belong to the song is
 * enough. One song at a time, on a thread of its own.
 */
namespace SongFetch {
enum class State {
  Idle,
  Running,
  Done,
  /** @brief Not possible here; downloading the whole pack may still work. */
  NeedsWholePack,
  Failed,
  Cancelled,
};

/**
 * @brief Starts getting a song. False if another one is still running.
 * @param sTarget the folder that gets the folder of the song
 * @param sFolder the folder in the zip file, if it is known, with a slash at
 * the end. The title and the artist don't matter then. */
bool Start(
    const std::string& sUrl, const std::string& sTitle,
    const std::string& sArtist, const std::string& sTarget,
    const std::string& sFolder = std::string());
void Cancel();
/** @brief Cancel, and wait until the thread is gone. */
void Shutdown();
}  // namespace SongFetch

#endif
