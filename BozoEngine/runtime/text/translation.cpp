// Translation files (bozo/text/translation.h): a small strict JSON reader for them, and their merging.
#include "bozo/text/translation.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <memory>
#include <string_view>
#include <cstdint>

namespace bozo::text
{
    namespace
    {
        // A JSON value: what the translation files need of JSON, every value read (numbers, true/false/null and
        // arrays checked and kept as their text) so a well-formed file never fails for a field we do not know.
        struct Value
        {
            enum Kind { Object, Array, String, Other } kind = Other;
            std::string text;                                       // String: the string; Other: its spelling
            std::string name;                                       // An object's member: its name
            std::vector<Value> members;                             // Object, in order
            std::vector<Value> items;                               // Array
        };

        class Reader
        {
        public:
            explicit Reader(const std::string &s) : s_(s) {}

            bool document(Value &v, std::string &error)
            {
                // A UTF-8 byte order mark is allowed (Notepad writes one).
                if (s_.compare(0, 3, "\xEF\xBB\xBF") == 0) at_ = 3;
                if (!value(v, 0) || (space(), at_ != s_.size() && fail("text after the end of the file's object")))
                {
                    error = "line " + std::to_string(line()) + ": " + error_;
                    return false;
                }
                return true;
            }

        private:
            const std::string &s_;
            size_t at_ = 0;
            std::string error_;

            size_t line() const { return 1 + std::count(s_.begin(), s_.begin() + std::min(at_, s_.size()), '\n'); }
            bool fail(const std::string &why) { if (error_.empty()) error_ = why; return true; }
            void space() { while (at_ < s_.size() && (s_[at_] == ' ' || s_[at_] == '\t' || s_[at_] == '\r' || s_[at_] == '\n')) ++at_; }

            bool value(Value &v, int depth)
            {
                if (depth > 64) { fail("nested too deep"); return false; }
                space();
                if (at_ >= s_.size()) { fail("the file ends where a value should be"); return false; }
                const char c = s_[at_];
                if (c == '{') return object(v, depth);
                if (c == '[') return array(v, depth);
                if (c == '"') { v.kind = Value::String; return string(v.text); }
                v.kind = Value::Other;
                const size_t start = at_;
                while (at_ < s_.size() && std::string_view("+-.0123456789eEtruefalsn").find(s_[at_]) != std::string_view::npos) ++at_;
                v.text = s_.substr(start, at_ - start);
                if (v.text == "true" || v.text == "false" || v.text == "null") return true;
                if (!v.text.empty() && (v.text[0] == '-' || (v.text[0] >= '0' && v.text[0] <= '9'))) return true;
                at_ = start;
                fail(std::string("unexpected '") + c + "' (a text needs double quotes)");
                return false;
            }

            bool object(Value &v, int depth)
            {
                v.kind = Value::Object;
                ++at_;
                space();
                if (at_ < s_.size() && s_[at_] == '}') { ++at_; return true; }
                for (;;)
                {
                    space();
                    std::string key;
                    if (at_ >= s_.size() || s_[at_] != '"') { fail("a name in double quotes expected"); return false; }
                    if (!string(key)) return false;
                    space();
                    if (at_ >= s_.size() || s_[at_] != ':') { fail("':' expected after \"" + key + "\""); return false; }
                    ++at_;
                    Value member;
                    if (!value(member, depth + 1)) return false;
                    member.name = std::move(key);
                    v.members.push_back(std::move(member));
                    space();
                    if (at_ < s_.size() && s_[at_] == ',') { ++at_; continue; }
                    if (at_ < s_.size() && s_[at_] == '}') { ++at_; return true; }
                    fail("',' or '}' expected (a missing comma, or a quote not closed before?)");
                    return false;
                }
            }

            bool array(Value &v, int depth)
            {
                v.kind = Value::Array;
                ++at_;
                space();
                if (at_ < s_.size() && s_[at_] == ']') { ++at_; return true; }
                for (;;)
                {
                    Value item;
                    if (!value(item, depth + 1)) return false;
                    v.items.push_back(std::move(item));
                    space();
                    if (at_ < s_.size() && s_[at_] == ',') { ++at_; continue; }
                    if (at_ < s_.size() && s_[at_] == ']') { ++at_; return true; }
                    fail("',' or ']' expected");
                    return false;
                }
            }

            static void put(std::string &out, uint32_t c)
            {
                out += encodeUtf8(std::u32string(1, static_cast<char32_t>(c)));
            }

            bool hex4(uint32_t &c)
            {
                if (at_ + 4 > s_.size()) return false;
                c = 0;
                for (int i = 0; i < 4; ++i)
                {
                    const char h = s_[at_++];
                    c = c * 16 + (h >= '0' && h <= '9' ? h - '0' : h >= 'a' && h <= 'f' ? h - 'a' + 10 : h >= 'A' && h <= 'F' ? h - 'A' + 10 : 99);
                    if (c > 0xFFFF) return false;
                }
                return true;
            }

            bool string(std::string &out)
            {
                ++at_;
                while (at_ < s_.size())
                {
                    const char c = s_[at_++];
                    if (c == '"') return true;
                    if (static_cast<unsigned char>(c) < 0x20) { fail(c == '\n' ? "a text runs past the end of its line (a missing closing quote? line breaks are written \\n)" : "a control character in a text"); return false; }
                    if (c != '\\') { out += c; continue; }
                    if (at_ >= s_.size()) break;
                    const char e = s_[at_++];
                    switch (e)
                    {
                    case '"': out += '"'; break;
                    case '\\': out += '\\'; break;
                    case '/': out += '/'; break;
                    case 'b': out += '\b'; break;
                    case 'f': out += '\f'; break;
                    case 'n': out += '\n'; break;
                    case 'r': out += '\r'; break;
                    case 't': out += '\t'; break;
                    case 'u':
                    {
                        uint32_t c1 = 0;
                        if (!hex4(c1)) { fail("\\u needs four hex digits"); return false; }
                        if (c1 >= 0xD800 && c1 < 0xDC00)
                        {
                            uint32_t c2 = 0;
                            if (at_ + 2 > s_.size() || s_[at_] != '\\' || s_[at_ + 1] != 'u' || (at_ += 2, !hex4(c2)) || c2 < 0xDC00 || c2 >= 0xE000)
                            { fail("a \\u surrogate without its pair"); return false; }
                            c1 = 0x10000 + ((c1 - 0xD800) << 10) + (c2 - 0xDC00);
                        }
                        put(out, c1);
                        break;
                    }
                    default: fail(std::string("unknown escape \\") + e + " (a backslash is written \\\\)"); return false;
                    }
                }
                fail("a text is not closed (missing double quote)");
                return false;
            }
        };

        const Value *member(const Value &object, const std::string &name)
        {
            for (const auto &m : object.members)
                if (m.name == name) return &m;
            return nullptr;
        }

        bool stringMember(const Value &object, const std::string &name, std::string &out, std::string &error, bool required)
        {
            const Value *v = member(object, name);
            if (!v) { if (required) error = "\"" + name + "\" is missing"; return !required; }
            if (v->kind != Value::String) { error = "\"" + name + "\" must be a text in double quotes"; return false; }
            out = v->text;
            return true;
        }
    } // namespace

    size_t Translation::messages() const
    {
        size_t n = 0;
        for (const auto &f : files) n += f.second.size();
        return n;
    }

    bool load(const std::filesystem::path &file, Translation &out, std::string &error)
    {
        std::ifstream in(file, std::ios::binary);
        if (!in) { error = "cannot be read"; return false; }
        const std::string s{std::istreambuf_iterator<char>(in), {}};
        std::u32string check;
        if (!decodeUtf8(s, check)) { error = "is not UTF-8 text (save it as UTF-8)"; return false; }
        Value root;
        if (!Reader(s).document(root, error)) return false;
        if (root.kind != Value::Object) { error = "the file must be one object, { ... }"; return false; }
        std::string format;
        if (!stringMember(root, "format", format, error, true)) return false;
        if (format != "bozo-translation-1") { error = "\"format\" is \"" + format + "\", not \"bozo-translation-1\""; return false; }
        Translation t;
        if (!stringMember(root, "language", t.language, error, true) || !stringMember(root, "name", t.name, error, false) ||
            !stringMember(root, "base", t.base, error, false) || !stringMember(root, "game", t.game, error, false) ||
            !stringMember(root, "author", t.author, error, false) || !stringMember(root, "notes", t.notes, error, false))
            return false;
        if (t.language.empty()) { error = "\"language\" is empty"; return false; }
        const Value *files = member(root, "files");
        if (files && files->kind != Value::Object) { error = "\"files\" must be an object, { ... }"; return false; }
        if (files)
            for (const auto &f : files->members)
            {
                if (f.kind != Value::Object) { error = "file \"" + f.name + "\" must be an object of messages"; return false; }
                auto &messages = t.files[f.name];
                for (const auto &m : f.members)
                {
                    if (m.kind != Value::String) { error = "message \"" + m.name + "\" of \"" + f.name + "\" must be a text in double quotes"; return false; }
                    messages[m.name] = m.text;
                }
            }
        t.sources.push_back(file);
        out = std::move(t);
        return true;
    }

    std::vector<Translation> loadAll(const std::vector<std::filesystem::path> &folders, const std::string &game,
                                     std::vector<std::string> &errors)
    {
        std::vector<Translation> list;
        for (const auto &folder : folders)
        {
            std::error_code ec;
            if (!std::filesystem::is_directory(folder, ec)) continue;
            std::vector<std::filesystem::path> files;
            for (const auto &entry : std::filesystem::directory_iterator(folder, ec))
            {
                auto ext = entry.path().extension().string();
                std::transform(ext.begin(), ext.end(), ext.begin(), [](unsigned char c) { return char(std::tolower(c)); });
                if (entry.is_regular_file(ec) && ext == ".json") files.push_back(entry.path());
            }
            std::sort(files.begin(), files.end());
            for (const auto &file : files)
            {
                Translation t;
                std::string error;
                if (!load(file, t, error)) { errors.push_back(file.string() + ": " + error); continue; }
                if (!t.game.empty() && !game.empty() && t.game != game) continue;
                auto same = std::find_if(list.begin(), list.end(), [&](const Translation &x) { return x.language == t.language; });
                if (same == list.end()) { list.push_back(std::move(t)); continue; }
                for (auto [to, from] : {std::pair{&same->name, &t.name}, std::pair{&same->base, &t.base},
                                        std::pair{&same->author, &t.author}, std::pair{&same->notes, &t.notes}})
                    if (!from->empty()) *to = *from;
                for (auto &f : t.files)
                    for (auto &m : f.second) same->files[f.first][m.first] = std::move(m.second);
                same->sources.push_back(file);
            }
        }
        return list;
    }

    bool decodeUtf8(const std::string &text, std::u32string &out)
    {
        out.clear();
        for (size_t i = 0; i < text.size();)
        {
            const auto b = static_cast<unsigned char>(text[i]);
            const int n = b < 0x80 ? 1 : (b & 0xE0) == 0xC0 ? 2 : (b & 0xF0) == 0xE0 ? 3 : (b & 0xF8) == 0xF0 ? 4 : 0;
            if (!n || i + n > text.size()) return false;
            char32_t c = n == 1 ? b : n == 2 ? b & 0x1F : n == 3 ? b & 0x0F : b & 0x07;
            for (int k = 1; k < n; ++k)
            {
                const auto x = static_cast<unsigned char>(text[i + k]);
                if ((x & 0xC0) != 0x80) return false;
                c = (c << 6) | (x & 0x3F);
            }
            if ((n == 2 && c < 0x80) || (n == 3 && c < 0x800) || (n == 4 && (c < 0x10000 || c > 0x10FFFF)) ||
                (c >= 0xD800 && c < 0xE000))
                return false;
            out += c;
            i += n;
        }
        return true;
    }

    std::string encodeUtf8(const std::u32string &text)
    {
        std::string out;
        for (const char32_t c : text)
        {
            if (c < 0x80) out += char(c);
            else if (c < 0x800) { out += char(0xC0 | (c >> 6)); out += char(0x80 | (c & 0x3F)); }
            else if (c < 0x10000) { out += char(0xE0 | (c >> 12)); out += char(0x80 | ((c >> 6) & 0x3F)); out += char(0x80 | (c & 0x3F)); }
            else { out += char(0xF0 | (c >> 18)); out += char(0x80 | ((c >> 12) & 0x3F)); out += char(0x80 | ((c >> 6) & 0x3F)); out += char(0x80 | (c & 0x3F)); }
        }
        return out;
    }
} // namespace bozo::text
