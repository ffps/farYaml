// FarYaml - source text helpers: comments and original text of fragments.
//
// yaml-cpp drops comments while parsing, so the plugin keeps the original text
// of the file and finds the comments itself. Positions of nodes (line and
// column) come from yaml-cpp.
//
// This header has no dependencies except the C++ standard library and is kept
// ASCII-only.

#pragma once

#include <algorithm>
#include <cstddef>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

struct DocInfo
{
    std::string text;                               // UTF-8, without BOM
    std::vector<size_t> starts;                     // offset of every line
    std::unordered_map<int, std::string> trailing;  // comment after code
    std::unordered_map<int, std::string> own;       // full-line comments
    std::unordered_set<int> claimedLeading;         // comments already shown
    std::unordered_set<int> claimedTrailing;
    bool multiDoc = false;                          // several "---" documents
    int encoding = 0;                               // of the file: 0 - UTF-8, 1 - UTF-8
                                                    //   with BOM, 2 - UTF-16 LE, 3 - UTF-16 BE

    void Init(std::string source)
    {
        text = std::move(source);

        starts.clear();
        starts.push_back(0);

        for (size_t i = 0; i < text.size(); ++i)
        {
            if (text[i] == '\n')
                starts.push_back(i + 1);
        }

        trailing.clear();
        own.clear();
        claimedLeading.clear();
        claimedTrailing.clear();

        ScanComments();
    }

    int LineCount() const
    {
        return static_cast<int>(starts.size());
    }

    // Line without the line break.
    std::string Line(int index) const
    {
        if (index < 0 || index >= LineCount())
            return std::string();

        const size_t begin = starts[static_cast<size_t>(index)];
        size_t end = (static_cast<size_t>(index) + 1 < starts.size())
            ? starts[static_cast<size_t>(index) + 1] - 1
            : text.size();

        if (end > begin && text[end - 1] == '\r')
            --end;

        return text.substr(begin, end - begin);
    }

    static bool IsBlankText(const std::string& s)
    {
        return s.find_first_not_of(" \t") == std::string::npos;
    }

    // "-" alone on a line: the dash of the next entry whose content starts on
    // the following line.
    static bool IsLoneDash(const std::string& s)
    {
        const size_t pos = s.find_first_not_of(" \t");

        if (pos == std::string::npos || s[pos] != '-')
            return false;

        const size_t rest = s.find_first_not_of(" \t", pos + 1);

        return rest == std::string::npos || s[rest] == '#';
    }

    static bool IsMarkerText(const std::string& s)
    {
        return s.size() >= 3 &&
            (s.compare(0, 3, "---") == 0 || s.compare(0, 3, "...") == 0) &&
            (s.size() == 3 || s[3] == ' ' || s[3] == '\t');
    }

    // First line of the block of full-line comments directly above `line`.
    int LeadingStart(int line) const
    {
        int first = line;

        while (first > 0 && own.count(first - 1))
            --first;

        return first;
    }

    // Comment text for an entry that starts on `line`: the comment lines right
    // above it and the comment at the end of the line. Every comment is given
    // to one entry only.
    std::string Describe(int line, bool allowTrailing)
    {
        std::string result;

        if (line < 0)
            return result;

        if (!claimedLeading.count(line))
        {
            const int first = LeadingStart(line);

            if (first < line)
            {
                claimedLeading.insert(line);

                for (int l = first; l < line; ++l)
                    Append(result, own.find(l)->second);
            }
        }

        if (allowTrailing && !claimedTrailing.count(line))
        {
            const auto it = trailing.find(line);

            if (it != trailing.end())
            {
                claimedTrailing.insert(line);
                Append(result, it->second);
            }
        }

        return result;
    }

    // Last line of a fragment that ends at `end` and starts at `first`:
    // blank lines, comments and document markers at the end are not included.
    int TrimEnd(int first, int end) const
    {
        while (end > first)
        {
            const std::string s = Line(end);

            if (own.count(end) || IsBlankText(s) || IsMarkerText(s) || IsLoneDash(s))
                --end;
            else
                break;
        }

        return end;
    }

    // Last line of the child entries. `lines` are the start lines of the
    // entries in the order of the document; they must be increasing and lie
    // inside the parent. Returns false when the lines cannot be trusted
    // (aliases, flow style on one line, ...).
    bool ComputeEnds(
        int parentLine, int parentEnd,
        const std::vector<int>& lines, std::vector<int>& ends) const
    {
        const size_t count = lines.size();
        ends.assign(count, -1);

        for (size_t i = 0; i < count; ++i)
        {
            if (lines[i] < 0 || lines[i] > parentEnd)
                return false;

            if (i == 0 ? lines[i] < parentLine : lines[i] <= lines[i - 1])
                return false;
        }

        for (size_t i = 0; i < count; ++i)
        {
            int end = (i + 1 < count)
                ? LeadingStart(lines[i + 1]) - 1
                : parentEnd;

            end = (std::min)(end, parentEnd);
            end = (std::max)(end, lines[i]);

            ends[i] = TrimEnd(lines[i], end);
        }

        return true;
    }

    // Original text of an entry: the comment block above it, the lines from
    // `nodeLine` to `endLine`. The first line is cut at `cut`, the other lines
    // lose up to `cut` leading spaces, so the entry starts at column 0.
    std::string Extract(int nodeLine, int endLine, int cut) const
    {
        std::string result;

        if (cut < 0)
            cut = 0;

        for (int l = LeadingStart(nodeLine); l <= endLine; ++l)
        {
            std::string s = Line(l);

            if (l == nodeLine)
            {
                s = (static_cast<size_t>(cut) <= s.size())
                    ? s.substr(static_cast<size_t>(cut))
                    : std::string();
            }
            else
            {
                size_t k = 0;

                while (k < s.size() && k < static_cast<size_t>(cut) && s[k] == ' ')
                    ++k;

                s.erase(0, k);
            }

            result += s;
            result += '\n';
        }

        return result;
    }

    // Splits text into lines (CR LF and LF), no line breaks in the result.
    static std::vector<std::string> SplitLines(const std::string& value)
    {
        std::vector<std::string> lines;
        size_t pos = 0;

        while (pos < value.size())
        {
            size_t end = value.find('\n', pos);
            const bool last = (end == std::string::npos);

            if (last)
                end = value.size();

            size_t stop = end;

            if (stop > pos && value[stop - 1] == '\r')
                --stop;

            lines.push_back(value.substr(pos, stop - pos));
            pos = last ? value.size() : end + 1;
        }

        return lines;
    }

    // Text of the file after the entry is replaced by `edited`: the text made
    // by Extract() and then changed by the user. The entry is the comment
    // block above it plus the lines nodeLine..endLine; `col` is the column
    // where it starts. The first line of the entry keeps what stands before
    // `col` (indent, "- "), the other lines are indented by `col` spaces.
    // Everything outside the entry stays byte for byte as it was.
    bool Splice(
        int nodeLine, int col, int endLine, const std::string& edited,
        std::string& result, std::string& problem) const
    {
        if (nodeLine < 0 || col < 0 || endLine < nodeLine || endLine >= LineCount())
        {
            problem = "The entry cannot be located in the file";
            return false;
        }

        const std::string eol =
            (text.find("\r\n") != std::string::npos) ? "\r\n" : "\n";

        std::vector<std::string> lines = SplitLines(edited);

        while (!lines.empty() && IsBlankText(lines.back()))
            lines.pop_back();

        const std::string first = Line(nodeLine);
        const std::string prefix = first.substr(0, (std::min)(static_cast<size_t>(col), first.size()));

        size_t lead = first.find_first_not_of(' ');

        if (lead == std::string::npos)
            lead = 0;

        // The first line that is not a comment is the entry itself.
        size_t code = lines.size();

        for (size_t i = 0; i < lines.size(); ++i)
        {
            const size_t p = lines[i].find_first_not_of(" \t");

            if (p != std::string::npos && lines[i][p] != '#')
            {
                code = i;
                break;
            }
        }

        if (code == lines.size() && prefix.find_first_not_of(' ') != std::string::npos)
        {
            problem = "The first entry of a list item cannot be removed this way";
            return false;
        }

        std::string replacement;

        for (size_t i = 0; i < lines.size(); ++i)
        {
            if (IsBlankText(lines[i]))
                ;                                   // blank line: no indent
            else if (i < code)
                replacement.append(lead, ' ').append(lines[i]);
            else if (i == code)
                replacement.append(prefix).append(lines[i]);
            else
                replacement.append(static_cast<size_t>(col), ' ').append(lines[i]);

            replacement += eol;
        }

        const size_t from = starts[static_cast<size_t>(LeadingStart(nodeLine))];
        const size_t to = (static_cast<size_t>(endLine) + 1 < starts.size())
            ? starts[static_cast<size_t>(endLine) + 1]
            : text.size();

        result = text.substr(0, from) + replacement + text.substr(to);
        return true;
    }

private:
    static void Append(std::string& to, const std::string& part)
    {
        if (part.empty())
            return;

        if (!to.empty())
            to += ' ';

        to += part;
    }

    static std::string CleanComment(const std::string& raw)
    {
        size_t begin = 0;

        while (begin < raw.size() &&
               (raw[begin] == '#' || raw[begin] == ' ' || raw[begin] == '\t'))
            ++begin;

        size_t end = raw.size();

        while (end > begin &&
               (raw[end - 1] == ' ' || raw[end - 1] == '\t' || raw[end - 1] == '\r'))
            --end;

        return raw.substr(begin, end - begin);
    }

    // Finds the comments. Understands enough of YAML to skip "#" inside quoted
    // strings and block scalars ("|" and ">").
    void ScanComments()
    {
        bool inBlock = false;       // inside a block scalar
        int blockParent = -1;       // content must be indented deeper than this
        char quote = 0;             // inside a quoted scalar over several lines

        const int count = LineCount();

        for (int ln = 0; ln < count; ++ln)
        {
            const std::string s = Line(ln);
            const size_t len = s.size();

            size_t indent = 0;

            while (indent < len && s[indent] == ' ')
                ++indent;

            if (inBlock)
            {
                if (IsBlankText(s))
                    continue;

                if (indent == 0 && IsMarkerText(s))
                    inBlock = false;
                else if (static_cast<int>(indent) > blockParent)
                    continue;
                else
                    inBlock = false;
            }

            size_t i = 0;
            bool hasCode = false;
            char lastSig = 0;
            size_t nodeCol = indent;
            long dashCol = -1;
            bool pendingNode = false;

            if (quote)
            {
                const size_t closed = FindQuoteEnd(s, 0, quote);

                if (closed == std::string::npos)
                    continue;

                quote = 0;
                i = closed;
                hasCode = true;
                lastSig = 'q';
            }

            while (i < len)
            {
                const char c = s[i];

                if (c == ' ' || c == '\t')
                {
                    ++i;
                    continue;
                }

                const char prev = (i == 0) ? ' ' : s[i - 1];

                if (c == '#' && (prev == ' ' || prev == '\t'))
                {
                    const std::string comment = CleanComment(s.substr(i + 1));

                    if (hasCode)
                        trailing[ln] = comment;
                    else
                        own[ln] = comment;

                    break;
                }

                if (pendingNode)
                {
                    nodeCol = i;
                    pendingNode = false;
                }

                // "- " sequence entry
                if (c == '-' &&
                    (i + 1 == len || s[i + 1] == ' ' || s[i + 1] == '\t') &&
                    (lastSig == 0 || lastSig == '-'))
                {
                    dashCol = static_cast<long>(i);
                    pendingNode = true;
                    hasCode = true;
                    lastSig = '-';
                    ++i;
                    continue;
                }

                // quoted scalar
                if ((c == '"' || c == '\'') &&
                    (prev == ' ' || prev == '\t' || prev == '[' || prev == '{' ||
                     prev == ',' || prev == ':'))
                {
                    const size_t closed = FindQuoteEnd(s, i + 1, c);

                    hasCode = true;
                    lastSig = 'q';

                    if (closed == std::string::npos)
                    {
                        quote = c;
                        break;
                    }

                    i = closed;
                    continue;
                }

                // ":" after a key
                if (c == ':' && (i + 1 == len || s[i + 1] == ' ' || s[i + 1] == '\t'))
                {
                    hasCode = true;
                    lastSig = ':';
                    ++i;
                    continue;
                }

                // block scalar header: "|", ">", "|-", ">2+", ...
                if ((c == '|' || c == '>') &&
                    (lastSig == ':' || lastSig == '-' || lastSig == 0))
                {
                    size_t j = i + 1;

                    while (j < len &&
                           ((s[j] >= '0' && s[j] <= '9') || s[j] == '+' || s[j] == '-'))
                        ++j;

                    size_t k = j;

                    while (k < len && (s[k] == ' ' || s[k] == '\t'))
                        ++k;

                    if (k == len || s[k] == '#')
                    {
                        inBlock = true;

                        if (lastSig == ':')
                            blockParent = static_cast<int>(nodeCol);
                        else if (lastSig == '-')
                            blockParent = static_cast<int>(dashCol);
                        else
                            blockParent = -1;

                        hasCode = true;
                        i = j;
                        continue;
                    }
                }

                hasCode = true;
                lastSig = c;
                ++i;
            }
        }
    }

    // Position after the closing quote, npos if the string is not closed on
    // this line. `from` is the position after the opening quote.
    static size_t FindQuoteEnd(const std::string& s, size_t from, char quote)
    {
        size_t j = from;

        while (j < s.size())
        {
            if (quote == '"' && s[j] == '\\')
            {
                j += 2;
                continue;
            }

            if (s[j] == quote)
            {
                if (quote == '\'' && j + 1 < s.size() && s[j + 1] == '\'')
                {
                    j += 2;
                    continue;
                }

                return j + 1;
            }

            ++j;
        }

        return std::string::npos;
    }
};
