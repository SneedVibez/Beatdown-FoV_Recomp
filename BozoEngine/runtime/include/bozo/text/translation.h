// Translation files: a game's text in another language, or fixes to its own, as UTF-8 JSON a player can write and
// share. The engine reads them; the port knows its game's text (where each file's messages are, how its font codes
// them) and lays the result over the disc (bozo/libs/cd.h, DiscImage::addData / replaceFile).
//
//   {
//     "format": "bozo-translation-1",
//     "game": "SCUS-97111",            // the serial it is for; optional ("" or missing: any game)
//     "language": "es",                // its key: a language of the game's own, or a new one
//     "name": "Español",               // its name, in itself
//     "base": "en",                    // optional: the game's language a new one starts from (its menus, its text)
//     "author": "...", "notes": "...", // optional, shown to players
//     "files": {                       // the port's names for the game's text files
//       "gedit/s01/s01": { "100": "Texto del mensaje 100", "101": "..." }
//     }
//   }
//
// What a message's text holds (line breaks as "\n", a game's own codes in braces) is the port's to say: see its docs.
#pragma once

#include <filesystem>
#include <map>
#include <string>
#include <vector>

namespace bozo::text
{
    struct Translation
    {
        std::string language, name, base, game, author, notes;
        std::vector<std::filesystem::path> sources; // the files it came from, in order
        // file -> message -> text (UTF-8), as the files name them.
        std::map<std::string, std::map<std::string, std::string>> files;

        size_t messages() const;
    };

    // One file. False, with the reason (and the line it was found on), when it is not a translation file.
    bool load(const std::filesystem::path &file, Translation &out, std::string &error);

    // Every *.json in the folders (missing folders skipped), the folders in order and their files by name. Files of
    // the same language add to the first's text, a later one's messages replacing the earlier ones'. Files for
    // another game (their "game" is not `game`) are left out; a file that cannot be read is left out with its error
    // in `errors`. The languages in the order they were first found.
    std::vector<Translation> loadAll(const std::vector<std::filesystem::path> &folders, const std::string &game,
                                     std::vector<std::string> &errors);

    // UTF-8 helpers for ports: the code points of a string (false on a malformed sequence), and back.
    bool decodeUtf8(const std::string &text, std::u32string &out);
    std::string encodeUtf8(const std::u32string &text);
} // namespace bozo::text
