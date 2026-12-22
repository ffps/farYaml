// FarYaml - FAR Manager 3 (x64) plugin.
// Opens YAML files like archives: the document tree is shown on the file panel
// (mappings and sequences are "folders", scalars are "files").
//
// NOTE: keep this file ASCII-only (use \uXXXX escapes) so it compiles the same
// regardless of the source code page.

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cwchar>
#include <cwctype>
#include <limits>
#include <memory>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

#include <yaml-cpp/yaml.h>
#include "plugin.hpp"

#include "docinfo.h"
#include "version.h"

static PluginStartupInfo g_fpsi{};

static const GUID PluginGuid =
{
    0x8c5b71a1, 0x4c42, 0x4e21,
    { 0x91, 0x2a, 0x27, 0x11, 0x6b, 0x40, 0x8d, 0x13 }
};

static const GUID DialogGuid =
{
    0x8c5b71a3, 0x4c42, 0x4e21,
    { 0x91, 0x2a, 0x27, 0x11, 0x6b, 0x40, 0x8d, 0x13 }
};

static const GUID CopyDialogGuid =
{
    0x8c5b71a4, 0x4c42, 0x4e21,
    { 0x91, 0x2a, 0x27, 0x11, 0x6b, 0x40, 0x8d, 0x13 }
};

// ---------------------------------------------------------------------------
// Data model
// ---------------------------------------------------------------------------

// Children are created lazily (on first visit of a "folder"), so huge files and
// alias-heavy documents do not blow up memory: only the visited part is built.
struct TreeNode
{
    std::wstring name;              // unique, file-system safe name on the panel
    YAML::Node yaml;                // handle to the parsed node (cheap to copy)
    YAML::Node key;                 // original key (entries of a mapping only)
    bool inMap = false;             // true: entry of a mapping, false: sequence item
    TreeNode* parent = nullptr;
    bool built = false;
    std::vector<std::unique_ptr<TreeNode>> children;

    DocInfo* doc = nullptr;         // source text and comments (may be null)
    size_t index = 0;               // position among the siblings
    std::wstring description;       // comment shown in the Description column
    int line = -1;                  // start of the entry in the source text
    int col = -1;                   //   (0-based, -1 - unknown)
    int endLine = -1;               // last source line of the entry
    bool rangeOk = false;           // line/endLine may be used to cut the text
};

struct YamlPanel
{
    std::wstring hostFile;          // full path of the YAML file
    std::wstring title;             // panel title (rebuilt on every query)
    std::wstring curDir;            // current "directory" inside the document
    FILETIME fileTime{};            // time stamp of the host file
    std::shared_ptr<DocInfo> docInfo;
    std::unique_ptr<TreeNode> root;
    TreeNode* current = nullptr;
};

struct LoadError
{
    std::wstring location;          // "Line N, column M" (may be empty)
    std::wstring text;
    int line = 0;                   // 1-based, 0 - unknown
    int column = 0;                 // 1-based, 0 - unknown
};

struct AnalysisContext
{
    std::wstring fileName;
    YAML::Node document;            // parsed once in AnalyseW, reused by OpenW
    std::shared_ptr<DocInfo> docInfo;
    bool failed = false;            // the file is not valid YAML
    LoadError error;
};

static bool IsContainer(const YAML::Node& n)
{
    return n.IsMap() || n.IsSequence();
}

// ---------------------------------------------------------------------------
// Strings
// ---------------------------------------------------------------------------

static std::wstring ToWide(const std::string& value)
{
    if (value.empty())
        return {};

    const int size = MultiByteToWideChar(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
        nullptr, 0);

    if (size <= 0)
        return std::wstring(value.begin(), value.end());

    std::wstring result(static_cast<size_t>(size), L'\0');

    MultiByteToWideChar(
        CP_UTF8, 0, value.data(), static_cast<int>(value.size()),
        result.data(), size);

    return result;
}

static wchar_t* DupString(const std::wstring& s)
{
    wchar_t* p = new wchar_t[s.size() + 1];
    std::wmemcpy(p, s.c_str(), s.size() + 1);
    return p;
}

static bool IsReservedName(const std::wstring& s)
{
    std::wstring base = s.substr(0, s.find(L'.'));

    while (!base.empty() && base.back() == L' ')
        base.pop_back();

    std::transform(base.begin(), base.end(), base.begin(),
        [](wchar_t ch) { return static_cast<wchar_t>(std::towupper(ch)); });

    if (base == L"CON" || base == L"PRN" || base == L"AUX" || base == L"NUL")
        return true;

    return base.size() == 4 &&
        (base.compare(0, 3, L"COM") == 0 || base.compare(0, 3, L"LPT") == 0) &&
        base[3] >= L'1' && base[3] <= L'9';
}

// Turns a YAML key into a name that is valid both on the panel and as a file
// name (FAR creates DestPath\FileName for F3/F5, so they must match).
// Characters that are common in keys ("/", "\", ":") are replaced by look-alike
// Unicode characters, the rest by "_".
static std::wstring PanelName(const std::wstring& key)
{
    std::wstring s;
    s.reserve(key.size());

    for (wchar_t ch : key)
    {
        switch (ch)
        {
        case L'/':  s += L'\u2215'; break;   // DIVISION SLASH
        case L'\\': s += L'\u29F5'; break;   // REVERSE SOLIDUS OPERATOR
        case L':':  s += L'\uA789'; break;   // MODIFIER LETTER COLON
        case L'*': case L'?': case L'"':
        case L'<': case L'>': case L'|':
            s += L'_';
            break;
        default:
            s += (ch < 0x20) ? L' ' : ch;
            break;
        }
    }

    if (s.size() > 200)
        s.resize(200);

    if (s.empty())
        return L"(empty)";

    if (s.back() == L' ' || s.back() == L'.')
        s += L'_';

    if (IsReservedName(s))
        s.insert(s.begin(), L'_');

    return s;
}

static std::wstring UniqueName(
    const std::wstring& name,
    std::unordered_set<std::wstring>& used)
{
    auto fold = [](std::wstring s)
    {
        std::transform(s.begin(), s.end(), s.begin(),
            [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });
        return s;
    };

    if (used.insert(fold(name)).second)
        return name;

    for (size_t n = 2;; ++n)
    {
        std::wstring candidate = name + L" (" + std::to_wstring(n) + L")";

        if (used.insert(fold(candidate)).second)
            return candidate;
    }
}

static std::wstring KeyText(const YAML::Node& key)
{
    if (key.IsScalar())
        return ToWide(key.Scalar());

    if (key.IsNull())
        return L"~";

    return L"(complex key)";
}

// ---------------------------------------------------------------------------
// Loading
// ---------------------------------------------------------------------------

// Read through WinAPI to support Unicode paths.
static YAML::Node LoadYamlFile(const std::wstring& fileName, std::shared_ptr<DocInfo>& info)
{
    HANDLE file = CreateFileW(
        fileName.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    if (file == INVALID_HANDLE_VALUE)
        throw std::runtime_error("Cannot open YAML file");

    LARGE_INTEGER fileSize{};
    if (!GetFileSizeEx(file, &fileSize) ||
        fileSize.QuadPart < 0 ||
        fileSize.QuadPart > 64LL * 1024 * 1024)
    {
        CloseHandle(file);
        throw std::runtime_error("Invalid YAML file size (limit is 64 MB)");
    }

    std::string content;
    try {
        content.resize(static_cast<size_t>(fileSize.QuadPart));
    } catch (...) {
        CloseHandle(file);
        throw;
    }

    size_t offset = 0;
    while (offset < content.size())
    {
        const DWORD chunk = static_cast<DWORD>(
            (std::min)(content.size() - offset,
                static_cast<size_t>((std::numeric_limits<DWORD>::max)())));
        DWORD bytesRead = 0;

        if (!ReadFile(file, &content[offset], chunk, &bytesRead, nullptr) ||
            bytesRead == 0)
        {
            CloseHandle(file);
            throw std::runtime_error("Cannot read YAML file");
        }
        offset += bytesRead;
    }

    CloseHandle(file);

    // The text is kept for comments and fragments: UTF-8 without BOM
    // (UTF-16 is converted, UTF-32 is not supported: no comments then).
    info.reset();
    {
        const unsigned char* b = reinterpret_cast<const unsigned char*>(content.data());
        const size_t n = content.size();
        std::string source;
        bool usable = true;
        int encoding = 0;

        if (n >= 4 &&
            ((b[0] == 0xFF && b[1] == 0xFE && b[2] == 0 && b[3] == 0) ||
             (b[0] == 0 && b[1] == 0 && b[2] == 0xFE && b[3] == 0xFF)))
        {
            usable = false;
        }
        else if (n >= 2 && ((b[0] == 0xFF && b[1] == 0xFE) || (b[0] == 0xFE && b[1] == 0xFF)))
        {
            const bool bigEndian = (b[0] == 0xFE);
            encoding = bigEndian ? 3 : 2;
            std::wstring wide((n - 2) / 2, L'\0');

            for (size_t i = 0; i < wide.size(); ++i)
            {
                const unsigned lo = bigEndian ? b[2 + 2 * i + 1] : b[2 + 2 * i];
                const unsigned hi = bigEndian ? b[2 + 2 * i] : b[2 + 2 * i + 1];
                wide[i] = static_cast<wchar_t>((hi << 8) | lo);
            }

            if (!wide.empty())
            {
                const int size = WideCharToMultiByte(
                    CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                    nullptr, 0, nullptr, nullptr);

                if (size > 0)
                {
                    source.resize(static_cast<size_t>(size));
                    WideCharToMultiByte(
                        CP_UTF8, 0, wide.data(), static_cast<int>(wide.size()),
                        &source[0], size, nullptr, nullptr);
                }
                else
                {
                    usable = false;
                }
            }
        }
        else if (n >= 3 && b[0] == 0xEF && b[1] == 0xBB && b[2] == 0xBF)
        {
            source = content.substr(3);
            encoding = 1;
        }
        else
        {
            source = content;
        }

        if (usable)
        {
            info = std::make_shared<DocInfo>();
            info->Init(std::move(source));
            info->encoding = encoding;
        }
    }

    // A file may contain several documents separated by "---".
    // One document is shown as is; several are shown as a sequence.
    std::vector<YAML::Node> documents = YAML::LoadAll(content);

    if (info && documents.size() > 1)
        info->multiDoc = true;

    if (documents.empty())
        return YAML::Node();

    if (documents.size() == 1)
        return documents[0];

    YAML::Node all(YAML::NodeType::Sequence);
    for (const YAML::Node& doc : documents)
        all.push_back(doc);

    return all;
}

static std::string LimitText(std::string text)
{
    if (text.size() > 512)
        text.resize(512);

    return text;
}

static void EnsureChildren(TreeNode* node)
{
    if (node->built)
        return;

    node->built = true;

    const YAML::Node& source = node->yaml;
    std::unordered_set<std::wstring> used;

    auto add = [&](const std::wstring& rawName, const YAML::Node& value,
                   const YAML::Node& key, bool inMap)
    {
        auto child = std::make_unique<TreeNode>();
        child->name = UniqueName(PanelName(rawName), used);
        child->yaml = value;
        child->key = key;
        child->inMap = inMap;
        child->parent = node;
        child->doc = node->doc;
        child->index = node->children.size();

        // Position of the entry in the source: the key for mappings, the item
        // itself for sequences.
        const YAML::Mark mark = inMap ? key.Mark() : value.Mark();

        if (!mark.is_null())
        {
            child->line = mark.line;
            child->col = mark.column;
        }

        // Empty sequence items have no reliable position: no comment for them.
        if (node->doc && child->line >= 0 && !(!inMap && value.IsNull()))
        {
            // A block item starts on the same line as its first entry; that
            // entry gets the comment at the end of the line.
            const bool blockItem = !inMap && IsContainer(value) &&
                value.Style() != YAML::EmitterStyle::Flow;

            child->description = ToWide(
                LimitText(node->doc->Describe(child->line, !blockItem)));
        }

        node->children.push_back(std::move(child));
    };

    if (source.IsMap())
    {
        for (auto it = source.begin(); it != source.end(); ++it)
            add(KeyText(it->first), it->second, it->first, true);
    }
    else if (source.IsSequence())
    {
        size_t index = 0;

        for (const auto& item : source)
            add(L"[" + std::to_wstring(index++) + L"]", item, YAML::Node(), false);
    }

    // Where the entries end in the source text (to cut fragments out of it).
    if (node->doc && node->rangeOk && !node->children.empty() &&
        source.Style() != YAML::EmitterStyle::Flow)
    {
        std::vector<int> lines;
        std::vector<int> ends;

        for (const auto& child : node->children)
            lines.push_back(child->line);

        if (node->doc->ComputeEnds(node->line, node->endLine, lines, ends))
        {
            for (size_t i = 0; i < node->children.size(); ++i)
            {
                node->children[i]->endLine = ends[i];
                node->children[i]->rangeOk = true;
            }
        }
    }
}

static size_t DepthOf(const TreeNode* node)
{
    size_t depth = 0;

    for (; node && node->parent; node = node->parent)
        ++depth;

    return depth;
}

static std::wstring PathOf(const TreeNode* node)
{
    std::vector<const TreeNode*> chain;

    for (; node && node->parent; node = node->parent)
        chain.push_back(node);

    std::wstring result;

    for (auto it = chain.rbegin(); it != chain.rend(); ++it)
    {
        if (!result.empty())
            result += L'\\';

        result += (*it)->name;
    }

    return result;
}

static TreeNode* FindChild(TreeNode* node, const std::wstring& name)
{
    EnsureChildren(node);

    for (auto& child : node->children)
    {
        if (child->name == name)
            return child.get();
    }

    return nullptr;
}

// ---------------------------------------------------------------------------
// Panel columns
// ---------------------------------------------------------------------------

static const wchar_t* ScalarTypeName(const YAML::Node& n)
{
    if (n.Tag() == "!")             // quoted scalar
        return L"str";

    const std::string& s = n.Scalar();

    if (s == "true" || s == "false" || s == "True" || s == "False" ||
        s == "TRUE" || s == "FALSE")
        return L"bool";

    if (s.empty() || s.size() > 64)
        return L"str";

    const size_t start = (s[0] == '+' || s[0] == '-') ? 1 : 0;

    if (start >= s.size())
        return L"str";

    const unsigned char first = static_cast<unsigned char>(s[start]);

    if (!(first >= '0' && first <= '9') && first != '.')
        return L"str";

    char* end = nullptr;

    errno = 0;
    std::strtoll(s.c_str(), &end, 10);
    if (errno == 0 && end == s.c_str() + s.size())
        return L"int";

    errno = 0;
    std::strtoll(s.c_str(), &end, 16);          // 0x1F
    if (errno == 0 && end == s.c_str() + s.size() &&
        s.size() > start + 2 && s[start] == '0' &&
        (s[start + 1] == 'x' || s[start + 1] == 'X'))
        return L"int";

    errno = 0;
    std::strtod(s.c_str(), &end);
    if (errno == 0 && end == s.c_str() + s.size())
        return L"float";

    return L"str";
}

static const wchar_t* TypeName(const YAML::Node& n)
{
    if (n.IsMap())      return L"map";
    if (n.IsSequence()) return L"seq";
    if (n.IsNull())     return L"null";
    if (n.IsScalar())   return ScalarTypeName(n);
    return L"?";
}

static std::wstring DisplayValue(const YAML::Node& n)
{
    if (n.IsMap())
        return L"{" + std::to_wstring(n.size()) + L"}";

    if (n.IsSequence())
        return L"[" + std::to_wstring(n.size()) + L"]";

    if (n.IsNull())
        return L"null";

    if (!n.IsScalar())
        return {};

    const size_t Limit = 512;
    const std::string& raw = n.Scalar();
    const bool cut = raw.size() > Limit;

    std::wstring s = ToWide(cut ? raw.substr(0, Limit) : raw);

    for (wchar_t& ch : s)
    {
        if (ch == L'\n')
            ch = L'\u00B6';             // pilcrow marks a line break
        else if (ch < 0x20)
            ch = L' ';
    }

    if (cut)
        s += L"...";

    return s;
}

static const wchar_t* const g_columnTitles[] = { L"Key", L"Type", L"Value", L"Description" };

static const PanelMode* GetPanelModes()
{
    static PanelMode modes[10];
    static bool ready = false;

    if (!ready)
    {
        for (PanelMode& mode : modes)
        {
            mode = {};
            mode.ColumnTypes = L"N,C0,C1,Z";
            mode.ColumnWidths = L"0,5,0,0";
            mode.ColumnTitles = g_columnTitles;
            mode.StatusColumnTypes = L"N";
            mode.StatusColumnWidths = L"0";
            mode.Flags = 0;
        }

        ready = true;
    }

    return modes;
}

// ---------------------------------------------------------------------------
// Extraction (F3 / F5 / quick view)
// ---------------------------------------------------------------------------

static bool WriteFileBytes(const std::wstring& path, const std::string& data)
{
    HANDLE file = CreateFileW(
        path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);

    if (file == INVALID_HANDLE_VALUE)
        return false;

    bool ok = true;
    size_t offset = 0;

    while (offset < data.size())
    {
        const DWORD chunk = static_cast<DWORD>(
            (std::min)(data.size() - offset,
                static_cast<size_t>(1u << 20)));
        DWORD written = 0;

        if (!WriteFile(file, data.data() + offset, chunk, &written, nullptr) ||
            written == 0)
        {
            ok = false;
            break;
        }

        offset += written;
    }

    CloseHandle(file);
    return ok;
}

static std::string ScalarText(const YAML::Node& n)
{
    return n.IsScalar() ? n.Scalar() : std::string();
}

// YAML fragment for sibling nodes: "key: value" pairs for mapping entries, a
// sequence for several sequence items, the bare item for a single one.
static YAML::Node BuildFragment(const std::vector<TreeNode*>& nodes)
{
    if (nodes.size() == 1 && !nodes[0]->inMap)
        return nodes[0]->yaml;

    if (nodes[0]->inMap)
    {
        YAML::Node map(YAML::NodeType::Map);

        for (TreeNode* n : nodes)
            map.force_insert(n->key, n->yaml);

        return map;
    }

    YAML::Node seq(YAML::NodeType::Sequence);

    for (TreeNode* n : nodes)
        seq.push_back(n->yaml);

    return seq;
}

static std::string EmitYaml(const YAML::Node& node)
{
    YAML::Emitter out;
    out << node;

    if (!out.good())
        throw std::runtime_error(out.GetLastError());

    std::string text(out.c_str(), out.size());
    text += '\n';
    return text;
}

static std::wstring JoinPath(const std::wstring& dir, const std::wstring& name)
{
    if (dir.empty())
        return name;

    if (dir.back() == L'\\' || dir.back() == L'/')
        return dir + name;

    return dir + L'\\' + name;
}

static std::wstring FileNameOf(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L"\\/");

    return (slash == std::wstring::npos) ? path : path.substr(slash + 1);
}

static std::wstring FileStem(const std::wstring& path)
{
    const size_t slash = path.find_last_of(L"\\/");
    std::wstring name =
        (slash == std::wstring::npos) ? path : path.substr(slash + 1);

    const size_t dot = name.find_last_of(L'.');

    if (dot != std::wstring::npos && dot > 0)
        name.resize(dot);

    return name;
}

// Original text of the nodes (comments included) when it can be used.
static bool SliceFragment(const std::vector<TreeNode*>& nodes, std::string& out)
{
    if (nodes.empty() || !nodes[0]->doc)
        return false;

    DocInfo* doc = nodes[0]->doc;

    // The document itself: the whole file.
    if (nodes.size() == 1 && !nodes[0]->parent)
    {
        out = doc->text;
        return true;
    }

    for (const TreeNode* n : nodes)
    {
        if (n->doc != doc || !n->parent || !n->rangeOk ||
            n->line < 0 || n->endLine < n->line)
            return false;
    }

    // Entries of a file with several documents are documents.
    const bool documents = doc->multiDoc && !nodes[0]->parent->parent;

    // Several sequence items keep their dashes, a single item is shown bare.
    const bool dashes = nodes.size() > 1 && !nodes[0]->inMap && !documents;

    std::string result;

    for (size_t i = 0; i < nodes.size(); ++i)
    {
        const TreeNode* n = nodes[i];
        int cut = n->col;

        if (dashes)
        {
            const std::string line = doc->Line(n->line);
            int c = n->col - 1;

            while (c >= 0 && static_cast<size_t>(c) < line.size() && line[static_cast<size_t>(c)] == ' ')
                --c;

            if (c < 0 || static_cast<size_t>(c) >= line.size() || line[static_cast<size_t>(c)] != '-')
                return false;

            cut = c;
        }

        if (documents && i > 0)
            result += "---\n";

        result += doc->Extract(n->line, n->endLine, cut);
    }

    // A fragment that is not valid YAML on its own (it uses an anchor defined
    // elsewhere, ...) is not used.
    try
    {
        YAML::LoadAll(result);
    }
    catch (...)
    {
        return false;
    }

    out = std::move(result);
    return true;
}

// YAML text of the nodes: the original text with comments if possible,
// otherwise text made by the emitter (comments are lost).
static std::string FragmentText(const std::vector<TreeNode*>& nodes)
{
    std::string text;

    if (SliceFragment(nodes, text))
        return text;

    return EmitYaml(BuildFragment(nodes));
}

// ---------------------------------------------------------------------------
// Helpers for the FAR side
// ---------------------------------------------------------------------------

static void ShowMessage(const std::wstring& text)
{
    if (!g_fpsi.Message)
        return;

    const wchar_t* lines[] = { L"YAML", text.c_str() };

    g_fpsi.Message(
        &PluginGuid, &DialogGuid,
        FMSG_WARNING | FMSG_MB_OK,
        nullptr, lines, 2, 0);
}

static bool IsYamlFile(const wchar_t* fileName)
{
    if (!fileName)
        return false;

    const std::wstring name(fileName);
    const size_t dot = name.find_last_of(L'.');

    if (dot == std::wstring::npos)
        return false;

    std::wstring ext = name.substr(dot);

    std::transform(
        ext.begin(), ext.end(), ext.begin(),
        [](wchar_t ch) { return static_cast<wchar_t>(std::towlower(ch)); });

    return ext == L".yaml" || ext == L".yml";
}

static void InitRoot(YamlPanel* panel, const YAML::Node& document)
{
    panel->root = std::make_unique<TreeNode>();
    panel->root->yaml = document;

    if (panel->docInfo)
    {
        DocInfo* doc = panel->docInfo.get();

        panel->root->doc = doc;
        panel->root->line = 0;
        panel->root->col = 0;
        panel->root->endLine = doc->TrimEnd(0, doc->LineCount() - 1);
        panel->root->rangeOk = true;
    }

    panel->current = panel->root.get();
}

static HANDLE CreatePanel(
    const std::wstring& fileName,
    const YAML::Node& document,
    std::shared_ptr<DocInfo> docInfo)
{
    auto panel = std::make_unique<YamlPanel>();
    panel->hostFile = fileName;

    WIN32_FILE_ATTRIBUTE_DATA data{};
    if (GetFileAttributesExW(fileName.c_str(), GetFileExInfoStandard, &data))
        panel->fileTime = data.ftLastWriteTime;

    panel->docInfo = std::move(docInfo);

    InitRoot(panel.get(), document);

    return reinterpret_cast<HANDLE>(panel.release());
}

// Returns the node behind the item under the cursor of our panel, or nullptr
// (for "..", for the case when the item is not ours, etc.). *isDotDot is set
// when the cursor is on "..".
static TreeNode* CurrentItemNode(YamlPanel* panel, HANDLE hPanel, bool* isDotDot = nullptr)
{
    if (isDotDot)
        *isDotDot = false;

    const intptr_t size =
        g_fpsi.PanelControl(hPanel, FCTL_GETCURRENTPANELITEM, 0, nullptr);

    if (size < static_cast<intptr_t>(sizeof(PluginPanelItem)))
        return nullptr;

    void* buffer = std::malloc(static_cast<size_t>(size));

    if (!buffer)
        return nullptr;

    FarGetPluginPanelItem request{};
    request.StructSize = sizeof(request);
    request.Size = static_cast<size_t>(size);
    request.Item = static_cast<PluginPanelItem*>(buffer);

    TreeNode* found = nullptr;

    if (g_fpsi.PanelControl(hPanel, FCTL_GETCURRENTPANELITEM, 0, &request))
    {
        const void* candidate = request.Item->UserData.Data;

        if (isDotDot && !candidate && request.Item->FileName &&
            std::wcscmp(request.Item->FileName, L"..") == 0)
            *isDotDot = true;

        for (auto& child : panel->current->children)
        {
            if (child.get() == candidate)
            {
                found = child.get();
                break;
            }
        }
    }

    std::free(buffer);
    return found;
}

static bool TryLoadYaml(
    const std::wstring& fileName,
    YAML::Node& document,
    std::shared_ptr<DocInfo>& docInfo,
    LoadError& error)
{
    try
    {
        document = LoadYamlFile(fileName, docInfo);
        return true;
    }
    catch (const YAML::Exception& e)
    {
        if (!e.mark.is_null())
        {
            error.line = e.mark.line + 1;
            error.column = e.mark.column + 1;
            error.location =
                L"Line " + std::to_wstring(e.mark.line + 1) +
                L", column " + std::to_wstring(e.mark.column + 1);
        }

        error.text = ToWide(e.msg.empty() ? std::string(e.what()) : e.msg);
    }
    catch (const std::exception& e)
    {
        error.text = ToWide(e.what());
    }
    catch (...)
    {
        error.text = L"Unknown error";
    }

    return false;
}

// Shows the error with "Edit" / "Close" buttons; "Edit" opens the file in the
// FAR editor positioned on the line with the error.
static void ShowLoadError(const std::wstring& fileName, const LoadError& error)
{
    if (!g_fpsi.Message)
        return;

    std::vector<const wchar_t*> items;
    items.push_back(L"YAML: invalid file");
    items.push_back(fileName.c_str());

    if (!error.location.empty())
        items.push_back(error.location.c_str());

    items.push_back(error.text.c_str());

    items.push_back(L"Edit");
    items.push_back(L"Close");

    const intptr_t button = g_fpsi.Message(
        &PluginGuid, &DialogGuid,
        FMSG_WARNING,
        nullptr, items.data(), items.size(), 2);

    if (button == 0 && g_fpsi.Editor)
    {
        g_fpsi.Editor(
            fileName.c_str(), nullptr, -1, -1, -1, -1,
            0,
            error.line > 0 ? error.line : -1,
            error.column > 0 ? error.column : -1,
            static_cast<uintptr_t>(-1));        // default code page (auto)
    }
}

// Command line: yaml:file.yml
static HANDLE OpenYamlFile(const std::wstring& path)
{
    try
    {
        YAML::Node document;
        std::shared_ptr<DocInfo> docInfo;
        LoadError error;

        if (!TryLoadYaml(path, document, docInfo, error))
        {
            ShowLoadError(path, error);
            return nullptr;
        }

        return CreatePanel(path, document, docInfo);
    }
    catch (...)
    {
        return nullptr;
    }
}

// Writes the text to a unique temporary "*.yaml" file (syntax highlighting in
// the viewer / editor). GetTempFileName creates a "*.tmp" placeholder to get a
// unique name, it is deleted together with the fragment.
static bool MakeTempYaml(
    const std::string& text, std::wstring& placeholder, std::wstring& yamlFile)
{
    wchar_t tempDir[MAX_PATH + 1]{};
    wchar_t tempFile[MAX_PATH + 1]{};

    if (!GetTempPathW(MAX_PATH, tempDir) ||
        !GetTempFileNameW(tempDir, L"fyv", 0, tempFile))
        return false;

    placeholder = tempFile;
    yamlFile = placeholder;

    if (yamlFile.size() > 4 &&
        lstrcmpiW(yamlFile.c_str() + yamlFile.size() - 4, L".tmp") == 0)
        yamlFile.resize(yamlFile.size() - 4);

    yamlFile += L".yaml";

    if (!WriteFileBytes(yamlFile, text))
    {
        DeleteFileW(placeholder.c_str());
        return false;
    }

    return true;
}

static std::wstring FragmentTitle(const YamlPanel* panel, const TreeNode* node)
{
    std::wstring title = PathOf(node);

    if (title.empty())
        title = FileNameOf(panel->hostFile);

    return title;
}

// F3 on a section: show its YAML fragment in the FAR viewer.
static void OpenFragment(YamlPanel* panel, TreeNode* node)
{
    const std::string text = FragmentText({ node });

    std::wstring placeholder;
    std::wstring yamlFile;

    if (!MakeTempYaml(text, placeholder, yamlFile))
        return;

    if (g_fpsi.Viewer)
    {
        const std::wstring title = FragmentTitle(panel, node);

        g_fpsi.Viewer(
            yamlFile.c_str(), title.c_str(), -1, -1, -1, -1,
            VF_DISABLEHISTORY, CP_UTF8);
    }

    DeleteFileW(yamlFile.c_str());
    DeleteFileW(placeholder.c_str());
}

// ---------------------------------------------------------------------------
// Editing (F4): changes of an entry are written back to the YAML file
// ---------------------------------------------------------------------------

static bool ReadWholeFile(const std::wstring& path, std::string& data)
{
    HANDLE file = CreateFileW(
        path.c_str(), GENERIC_READ,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);

    if (file == INVALID_HANDLE_VALUE)
        return false;

    LARGE_INTEGER size{};

    if (!GetFileSizeEx(file, &size) ||
        size.QuadPart < 0 || size.QuadPart > 64LL * 1024 * 1024)
    {
        CloseHandle(file);
        return false;
    }

    data.assign(static_cast<size_t>(size.QuadPart), '\0');

    size_t offset = 0;
    bool ok = true;

    while (offset < data.size())
    {
        const DWORD chunk = static_cast<DWORD>(
            (std::min)(data.size() - offset, static_cast<size_t>(1u << 24)));
        DWORD bytesRead = 0;

        if (!ReadFile(file, &data[offset], chunk, &bytesRead, nullptr) ||
            bytesRead == 0)
        {
            ok = false;
            break;
        }

        offset += bytesRead;
    }

    CloseHandle(file);
    return ok;
}

static void StripBom(std::string& text)
{
    if (text.size() >= 3 &&
        static_cast<unsigned char>(text[0]) == 0xEF &&
        static_cast<unsigned char>(text[1]) == 0xBB &&
        static_cast<unsigned char>(text[2]) == 0xBF)
        text.erase(0, 3);
}

// Text without the line break style and the blank lines at the end: used to
// find out whether the user changed anything.
static std::string CanonText(std::string text)
{
    StripBom(text);

    std::vector<std::string> lines = DocInfo::SplitLines(text);

    while (!lines.empty() && DocInfo::IsBlankText(lines.back()))
        lines.pop_back();

    std::string result;

    for (const std::string& line : lines)
    {
        result += line;
        result += '\n';
    }

    return result;
}

// Can the changes of the entry be written to the file?
static bool CanSplice(const TreeNode* node)
{
    const DocInfo* doc = node->doc;

    if (!doc)
        return false;

    if (!node->parent)                      // the whole document
        return true;

    if (!node->rangeOk || node->line < 0 || node->col < 0 ||
        node->endLine < node->line)
        return false;

    const std::string first = doc->Line(node->line);

    if (static_cast<size_t>(node->col) > first.size())
        return false;

    // A sequence item must start right after its dash (documents of a file
    // with several documents have no dash).
    const bool document = doc->multiDoc && !node->parent->parent;

    if (!node->inMap && !document)
    {
        const std::string prefix = first.substr(0, static_cast<size_t>(node->col));
        const size_t p = prefix.find_last_not_of(' ');

        if (p == std::string::npos || prefix[p] != '-')
            return false;
    }

    return true;
}

// The text of the whole file after the entry was replaced by `edited`. The
// result must be valid YAML.
static bool SpliceEdit(
    const TreeNode* node, const std::string& edited,
    std::string& newText, std::wstring& why)
{
    const DocInfo* doc = node->doc;
    std::string problem;

    if (!node->parent)
    {
        // The whole document: the edited text is the new file.
        std::string eol = (doc->text.find("\r\n") != std::string::npos) ? "\r\n" : "\n";
        std::string body = edited;

        StripBom(body);
        newText.clear();

        for (const std::string& line : DocInfo::SplitLines(body))
        {
            newText += line;
            newText += eol;
        }
    }
    else if (!doc->Splice(node->line, node->col, node->endLine, edited, newText, problem))
    {
        why = ToWide(problem);
        return false;
    }

    try
    {
        YAML::LoadAll(newText);
    }
    catch (const YAML::Exception& e)
    {
        why = ToWide(e.msg.empty() ? std::string(e.what()) : e.msg);

        if (!e.mark.is_null())
        {
            why = L"File line " + std::to_wstring(e.mark.line + 1) +
                L", column " + std::to_wstring(e.mark.column + 1) +
                L": " + why;
        }

        return false;
    }
    catch (const std::exception& e)
    {
        why = ToWide(e.what());
        return false;
    }

    return true;
}

// The file is saved in its own encoding.
static std::string EncodeHostText(const DocInfo& doc, const std::string& utf8)
{
    if (doc.encoding == 1)
        return std::string("\xEF\xBB\xBF") + utf8;

    if (doc.encoding == 2 || doc.encoding == 3)
    {
        const bool bigEndian = (doc.encoding == 3);
        const std::wstring wide = ToWide(utf8);
        std::string out;
        out.reserve(wide.size() * 2 + 2);

        auto put = [&](unsigned value)
        {
            const char lo = static_cast<char>(value & 0xFF);
            const char hi = static_cast<char>((value >> 8) & 0xFF);

            if (bigEndian)
            {
                out += hi;
                out += lo;
            }
            else
            {
                out += lo;
                out += hi;
            }
        };

        put(0xFEFF);

        for (wchar_t ch : wide)
            put(static_cast<unsigned>(ch));

        return out;
    }

    return utf8;
}

static bool SaveHostFile(YamlPanel* panel, const std::string& bytes, std::wstring& why)
{
    const std::wstring& path = panel->hostFile;

    WIN32_FILE_ATTRIBUTE_DATA data{};

    if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &data))
    {
        why = L"Cannot access the file";
        return false;
    }

    if (data.dwFileAttributes & FILE_ATTRIBUTE_READONLY)
    {
        why = L"The file is read-only";
        return false;
    }

    // The tree was built from the file as it was: never write over a file
    // that was changed by somebody else in the meantime.
    if (CompareFileTime(&data.ftLastWriteTime, &panel->fileTime) != 0)
    {
        why = L"The file was changed on disk after the panel was opened";
        return false;
    }

    // Write a new file and swap it in, so a failed write cannot damage the
    // original; fall back to writing in place.
    const std::wstring temp = path + L".faryaml.tmp";

    if (WriteFileBytes(temp, bytes))
    {
        if (ReplaceFileW(path.c_str(), temp.c_str(), nullptr,
                REPLACEFILE_IGNORE_MERGE_ERRORS, nullptr, nullptr))
            return true;

        DeleteFileW(temp.c_str());
    }

    if (WriteFileBytes(path, bytes))
        return true;

    why = L"Cannot write the file";
    return false;
}

// Reads the file again and rebuilds the tree, staying in the same section if
// it still exists.
static bool ReloadPanel(YamlPanel* panel, LoadError& error)
{
    YAML::Node document;
    std::shared_ptr<DocInfo> docInfo;

    if (!TryLoadYaml(panel->hostFile, document, docInfo, error))
        return false;

    std::vector<std::wstring> path;

    for (const TreeNode* n = panel->current; n && n->parent; n = n->parent)
        path.insert(path.begin(), n->name);

    WIN32_FILE_ATTRIBUTE_DATA data{};

    if (GetFileAttributesExW(panel->hostFile.c_str(), GetFileExInfoStandard, &data))
        panel->fileTime = data.ftLastWriteTime;

    panel->docInfo = std::move(docInfo);
    InitRoot(panel, document);

    TreeNode* node = panel->root.get();

    for (const std::wstring& name : path)
    {
        TreeNode* child = FindChild(node, name);

        if (!child || !IsContainer(child->yaml))
            break;

        node = child;
    }

    panel->current = node;
    return true;
}

static bool AskEditAgain(const std::wstring& why)
{
    if (!g_fpsi.Message)
        return false;

    const wchar_t* items[] =
    {
        L"YAML: changes were not saved",
        why.c_str(),
        L"&Edit again",
        L"&Discard"
    };

    return g_fpsi.Message(
        &PluginGuid, &DialogGuid, FMSG_WARNING,
        nullptr, items, 4, 2) == 0;
}

// F4: edit the entry (a key with its value, a section, a list item) in the FAR
// editor; the changes are written back to the YAML file.
static void EditEntry(YamlPanel* panel, HANDLE hPanel, TreeNode* node)
{
    if (!g_fpsi.Editor)
        return;

    std::string original;
    const bool spliceable = CanSplice(node) && SliceFragment({ node }, original);

    if (!spliceable)
        original = EmitYaml(BuildFragment({ node }));

    std::wstring placeholder;
    std::wstring yamlFile;

    if (!MakeTempYaml(original, placeholder, yamlFile))
        return;

    const std::wstring title = FragmentTitle(panel, node);

    for (;;)
    {
        g_fpsi.Editor(
            yamlFile.c_str(), title.c_str(), -1, -1, -1, -1,
            EF_DISABLEHISTORY, -1, -1, CP_UTF8);

        std::string edited;

        if (!ReadWholeFile(yamlFile, edited))
            break;

        if (CanonText(edited) == CanonText(original))
            break;                              // nothing changed

        if (!spliceable)
        {
            ShowMessage(L"Changes were not saved: the entry cannot be located in the file "
                        L"(alias or flow style)");
            break;
        }

        std::string newText;
        std::wstring why;

        if (SpliceEdit(node, edited, newText, why) &&
            SaveHostFile(panel, EncodeHostText(*node->doc, newText), why))
        {
            // The tree is rebuilt: `node` is not valid any more.
            LoadError error;

            if (!ReloadPanel(panel, error))
                ShowLoadError(panel->hostFile, error);

            g_fpsi.PanelControl(hPanel, FCTL_UPDATEPANEL, 1, nullptr);
            g_fpsi.PanelControl(hPanel, FCTL_REDRAWPANEL, 0, nullptr);
            break;
        }

        if (!AskEditAgain(why))
            break;
    }

    DeleteFileW(yamlFile.c_str());
    DeleteFileW(placeholder.c_str());
}

// F5: shows the copy dialog and writes the selected items as a YAML file.
// Returns 1 - done, 0 - error, -1 - cancelled.
static intptr_t CopyFragment(
    YamlPanel* panel,
    const std::vector<TreeNode*>& nodes,
    const std::wstring& destDir,
    bool silent)
{
    std::wstring defaultName;

    if (nodes.size() == 1)
    {
        defaultName = nodes[0]->name + L".yaml";
    }
    else
    {
        const std::wstring base = panel->current->parent
            ? panel->current->name
            : FileStem(panel->hostFile);

        defaultName = base + L"-selection.yaml";
    }

    std::wstring target = JoinPath(destDir, defaultName);

    if (!silent && g_fpsi.InputBox)
    {
        const std::wstring prompt = (nodes.size() == 1)
            ? L"Copy \"" + nodes[0]->name + L"\" to:"
            : L"Copy " + std::to_wstring(nodes.size()) + L" items to:";

        std::vector<wchar_t> buffer(4096);

        if (!g_fpsi.InputBox(
                &PluginGuid, &CopyDialogGuid,
                L"Copy", prompt.c_str(), L"Copy",
                target.c_str(), buffer.data(), buffer.size(),
                nullptr, FIB_BUTTONS | FIB_NOUSELASTHISTORY | FIB_EDITPATH))
            return -1;

        target = buffer.data();

        const size_t first = target.find_first_not_of(L" \t");
        const size_t last = target.find_last_not_of(L" \t");

        target = (first == std::wstring::npos)
            ? std::wstring()
            : target.substr(first, last - first + 1);

        if (target.size() >= 2 && target.front() == L'"' && target.back() == L'"')
            target = target.substr(1, target.size() - 2);

        if (target.empty())
            return -1;
    }

    // Relative names are relative to the default destination directory.
    const bool rooted =
        target[0] == L'\\' || target[0] == L'/' ||
        (target.size() >= 2 && target[1] == L':');

    if (!rooted)
        target = JoinPath(destDir, target);

    const bool wantsDirectory =
        target.back() == L'\\' || target.back() == L'/';

    wchar_t full[4096]{};
    const DWORD fullLen = GetFullPathNameW(
        target.c_str(), static_cast<DWORD>(sizeof(full) / sizeof(full[0])),
        full, nullptr);

    if (fullLen > 0 && fullLen < sizeof(full) / sizeof(full[0]))
        target = full;

    DWORD attributes = GetFileAttributesW(target.c_str());

    if (wantsDirectory ||
        (attributes != INVALID_FILE_ATTRIBUTES &&
         (attributes & FILE_ATTRIBUTE_DIRECTORY)))
    {
        target = JoinPath(target, defaultName);
        attributes = GetFileAttributesW(target.c_str());
    }

    // Never overwrite the file being browsed.
    wchar_t hostFull[4096]{};
    const DWORD hostLen = GetFullPathNameW(
        panel->hostFile.c_str(), static_cast<DWORD>(sizeof(hostFull) / sizeof(hostFull[0])),
        hostFull, nullptr);

    if (hostLen > 0 && lstrcmpiW(hostFull, target.c_str()) == 0)
    {
        ShowMessage(L"Cannot overwrite the YAML file being browsed");
        return -1;
    }

    if (!silent && attributes != INVALID_FILE_ATTRIBUTES)
    {
        const wchar_t* lines[] =
        {
            L"Copy", L"File already exists:", target.c_str(), L"Overwrite?"
        };

        const intptr_t answer = g_fpsi.Message(
            &PluginGuid, &DialogGuid,
            FMSG_WARNING | FMSG_MB_YESNO,
            nullptr, lines, 4, 0);

        if (answer != 0)
            return -1;
    }

    const std::string text = FragmentText(nodes);

    if (!WriteFileBytes(target, text))
    {
        ShowMessage(L"Cannot write file: " + target);
        return 0;
    }

    return 1;
}

// ---------------------------------------------------------------------------
// Exported functions
// ---------------------------------------------------------------------------

extern "C" {

void WINAPI SetStartupInfoW(const PluginStartupInfo* Info)
{
    if (Info)
        g_fpsi = *Info;
}

void WINAPI GetGlobalInfoW(GlobalInfo* Info)
{
    if (!Info)
        return;

    Info->StructSize = sizeof(GlobalInfo);
    Info->MinFarVersion = FARMANAGERVERSION;

    VersionInfo version{};
    version.Major = FARYAML_VERSION_MAJOR;
    version.Minor = FARYAML_VERSION_MINOR;
    version.Revision = FARYAML_VERSION_PATCH;
    version.Build = 0;
    version.Stage = VS_RELEASE;
    Info->Version = version;
    Info->Guid = PluginGuid;
    Info->Title = L"FarYaml";
    Info->Description = L"Browse YAML files like archives (read-only)";
    Info->Author = L"Claude (Anthropic)";
}

void WINAPI GetPluginInfoW(PluginInfo* Info)
{
    if (!Info)
        return;

    // No menu entries: the plugin is started by Enter on a YAML file
    // (and by the "yaml:" command line prefix).
    Info->StructSize = sizeof(PluginInfo);
    Info->Flags = PF_NONE;
    Info->CommandPrefix = L"yaml";
}

HANDLE WINAPI AnalyseW(const AnalyseInfo* Info)
{
    if (!Info || !Info->FileName || !IsYamlFile(Info->FileName))
        return nullptr;

    // Background callers (search, quick view...) must not show errors and
    // must not claim broken files.
    const bool interactive =
        (Info->OpMode & (OPM_FIND | OPM_QUICKVIEW | OPM_VIEW | OPM_EDIT)) == 0;

    try
    {
        auto context = std::make_unique<AnalysisContext>();
        context->fileName = Info->FileName;

        // Validate (and parse) the complete file; AnalyseInfo::Buffer may be
        // partial. The result is reused by OpenW.
        if (!TryLoadYaml(context->fileName, context->document, context->docInfo, context->error))
        {
            if (!interactive)
                return nullptr;

            context->failed = true;
        }

        return reinterpret_cast<HANDLE>(context.release());
    }
    catch (...)
    {
        return nullptr;
    }
}

HANDLE WINAPI OpenW(const OpenInfo* Info)
{
    if (!Info)
        return nullptr;

    try
    {
        switch (Info->OpenFrom)
        {
        case OPEN_ANALYSE:
        {
            const auto* openAnalyse =
                reinterpret_cast<const OpenAnalyseInfo*>(Info->Data);

            if (!openAnalyse || !openAnalyse->Handle)
                return nullptr;

            auto* context =
                reinterpret_cast<AnalysisContext*>(openAnalyse->Handle);

            if (context->failed)
            {
                ShowLoadError(context->fileName, context->error);
                return INVALID_HANDLE_VALUE;
            }

            return CreatePanel(context->fileName, context->document, context->docInfo);
        }

        case OPEN_COMMANDLINE:
        {
            const auto* cmd =
                reinterpret_cast<const OpenCommandLineInfo*>(Info->Data);

            if (!cmd || !cmd->CommandLine)
                return nullptr;

            std::wstring name = cmd->CommandLine;

            const size_t first = name.find_first_not_of(L" \t");
            const size_t last = name.find_last_not_of(L" \t");

            name = (first == std::wstring::npos)
                ? std::wstring()
                : name.substr(first, last - first + 1);

            if (name.size() >= 2 && name.front() == L'"' && name.back() == L'"')
                name = name.substr(1, name.size() - 2);

            if (name.empty())
                return nullptr;

            wchar_t full[MAX_PATH * 4]{};
            const DWORD len = GetFullPathNameW(
                name.c_str(), static_cast<DWORD>(sizeof(full) / sizeof(full[0])),
                full, nullptr);

            if (len > 0 && len < sizeof(full) / sizeof(full[0]))
                name = full;

            return OpenYamlFile(name);
        }

        default:
            return nullptr;
        }
    }
    catch (...)
    {
        return nullptr;
    }
}

void WINAPI CloseAnalyseW(const CloseAnalyseInfo* Info)
{
    if (!Info || !Info->Handle)
        return;

    delete reinterpret_cast<AnalysisContext*>(Info->Handle);
}

void WINAPI ClosePanelW(const ClosePanelInfo* Info)
{
    if (!Info || !Info->hPanel)
        return;

    delete reinterpret_cast<YamlPanel*>(Info->hPanel);
}

void WINAPI GetOpenPanelInfoW(OpenPanelInfo* Info)
{
    if (!Info)
        return;

    Info->StructSize = sizeof(OpenPanelInfo);

    auto* panel = reinterpret_cast<YamlPanel*>(Info->hPanel);

    if (!panel)
        return;

    try
    {
        panel->curDir = PathOf(panel->current);

        panel->title = L" YAML: " + FileNameOf(panel->hostFile);

        if (!panel->curDir.empty())
            panel->title += L"\\" + panel->curDir;

        panel->title += L' ';
    }
    catch (...)
    {
    }

    // No highlighting flags: FAR colors the items with its usual rules, so
    // sections (directory attribute) look like folders.
    Info->Flags = OPIF_ADDDOTS | OPIF_SHOWPRESERVECASE;

    Info->HostFile = panel->hostFile.c_str();
    Info->CurDir = panel->curDir.c_str();      // empty at the document root
    Info->Format = L"YAML";
    Info->PanelTitle = panel->title.c_str();

    Info->PanelModesArray = GetPanelModes();
    Info->PanelModesNumber = 10;
    Info->StartPanelMode = L'3';

    // Keep the order of keys as in the file.
    Info->StartSortMode = SM_UNSORTED;
    Info->StartSortOrder = 0;
}

intptr_t WINAPI GetFindDataW(GetFindDataInfo* Info)
{
    if (!Info || !Info->hPanel)
        return FALSE;

    auto* panel = reinterpret_cast<YamlPanel*>(Info->hPanel);

    Info->PanelItem = nullptr;
    Info->ItemsNumber = 0;

    PluginPanelItem* items = nullptr;
    size_t count = 0;

    auto release = [&]()
    {
        if (!items)
            return;

        for (size_t i = 0; i < count; ++i)
        {
            delete[] items[i].FileName;
            delete[] items[i].Description;

            if (items[i].CustomColumnData)
            {
                delete[] items[i].CustomColumnData[0];
                delete[] items[i].CustomColumnData[1];
                delete[] items[i].CustomColumnData;
            }
        }

        delete[] items;
        items = nullptr;
    };

    try
    {
        TreeNode* current = panel->current;

        // Recursive search (Alt+F7) over self-referencing aliases never ends
        // otherwise.
        if ((Info->OpMode & OPM_FIND) && DepthOf(current) > 16)
            return TRUE;

        EnsureChildren(current);

        count = current->children.size();

        if (count == 0)
            return TRUE;

        items = new PluginPanelItem[count]();

        for (size_t i = 0; i < count; ++i)
        {
            TreeNode* child = current->children[i].get();
            const YAML::Node& value = child->yaml;
            PluginPanelItem& item = items[i];

            item.FileName = DupString(child->name);

            const wchar_t** columns = new const wchar_t*[2]();
            item.CustomColumnData = columns;
            item.CustomColumnNumber = 2;
            columns[0] = DupString(TypeName(value));
            columns[1] = DupString(DisplayValue(value));

            item.Description = DupString(child->description);

            item.FileAttributes = IsContainer(value)
                ? FILE_ATTRIBUTE_DIRECTORY
                : FILE_ATTRIBUTE_NORMAL;

            item.FileSize = IsContainer(value) ? 0 : ScalarText(value).size();

            item.CreationTime = panel->fileTime;
            item.LastAccessTime = panel->fileTime;
            item.LastWriteTime = panel->fileTime;
            item.ChangeTime = panel->fileTime;

            item.UserData.Data = child;
        }

        Info->PanelItem = items;
        Info->ItemsNumber = count;
        return TRUE;
    }
    catch (...)
    {
        release();
        Info->PanelItem = nullptr;
        Info->ItemsNumber = 0;
        return FALSE;
    }
}

void WINAPI FreeFindDataW(const FreeFindDataInfo* Info)
{
    if (!Info || !Info->PanelItem)
        return;

    for (size_t i = 0; i < Info->ItemsNumber; ++i)
    {
        PluginPanelItem& item = Info->PanelItem[i];

        delete[] item.FileName;
        delete[] item.Description;

        if (item.CustomColumnData)
        {
            delete[] item.CustomColumnData[0];
            delete[] item.CustomColumnData[1];
            delete[] item.CustomColumnData;
        }
    }

    delete[] Info->PanelItem;
}

intptr_t WINAPI SetDirectoryW(const SetDirectoryInfo* Info)
{
    if (!Info || !Info->hPanel || !Info->Dir)
        return FALSE;

    auto* panel = reinterpret_cast<YamlPanel*>(Info->hPanel);

    try
    {
        const std::wstring path = Info->Dir;
        TreeNode* node = panel->current;
        size_t pos = 0;

        if (!path.empty() && (path[0] == L'\\' || path[0] == L'/'))
        {
            node = panel->root.get();
            pos = 1;
        }

        while (pos < path.size())
        {
            size_t end = path.find_first_of(L"\\/", pos);

            if (end == std::wstring::npos)
                end = path.size();

            const std::wstring part = path.substr(pos, end - pos);
            pos = end + 1;

            if (part.empty() || part == L".")
                continue;

            if (part == L"..")
            {
                if (!node->parent)
                    return FALSE;

                node = node->parent;
                continue;
            }

            TreeNode* child = FindChild(node, part);

            if (!child || !IsContainer(child->yaml))
                return FALSE;

            node = child;
        }

        panel->current = node;
        panel->curDir = PathOf(node);
        return TRUE;
    }
    catch (...)
    {
        return FALSE;
    }
}

// F5 / F6: the selected items are saved as a YAML file (after the copy dialog).
// F3 / F4 / quick view: Far asks for a temporary file with the item's content:
// the value for scalars, the YAML fragment for sections.
intptr_t WINAPI GetFilesW(GetFilesInfo* Info)
{
    if (!Info || !Info->hPanel || !Info->PanelItem || Info->ItemsNumber == 0)
        return 0;

    auto* panel = reinterpret_cast<YamlPanel*>(Info->hPanel);

    try
    {
        std::vector<TreeNode*> nodes;

        for (size_t i = 0; i < Info->ItemsNumber; ++i)
        {
            auto* node = static_cast<TreeNode*>(Info->PanelItem[i].UserData.Data);

            if (node)
                nodes.push_back(node);
        }

        if (nodes.empty())
            return 0;

        std::wstring destDir = Info->DestPath ? Info->DestPath : L"";

        if (destDir.empty())
        {
            wchar_t current[MAX_PATH * 4]{};
            const DWORD len = GetCurrentDirectoryW(
                static_cast<DWORD>(sizeof(current) / sizeof(current[0])), current);

            if (len > 0 && len < sizeof(current) / sizeof(current[0]))
                destDir = current;
        }

        if (Info->OpMode & (OPM_VIEW | OPM_QUICKVIEW | OPM_EDIT))
        {
            for (TreeNode* node : nodes)
            {
                const std::string content = IsContainer(node->yaml)
                    ? FragmentText({ node })
                    : ScalarText(node->yaml);

                if (!WriteFileBytes(JoinPath(destDir, node->name), content))
                    return 0;
            }

            return 1;
        }

        return CopyFragment(panel, nodes, destDir, (Info->OpMode & OPM_SILENT) != 0);
    }
    catch (const std::exception& e)
    {
        ShowMessage(ToWide(e.what()));
        return 0;
    }
    catch (...)
    {
        return 0;
    }
}

// Sorting: "by extension" sorts by the Type column, "by description" by the
// Description column (the order of the file is kept for equal values).
// -2 - FAR sorts as usual.
intptr_t WINAPI CompareW(const CompareInfo* Info)
{
    if (!Info || !Info->Item1 || !Info->Item2 ||
        (Info->Mode != SM_EXT && Info->Mode != SM_DESCR))
        return -2;

    const auto* a = static_cast<const TreeNode*>(Info->Item1->UserData.Data);
    const auto* b = static_cast<const TreeNode*>(Info->Item2->UserData.Data);

    if (!a || !b)
        return -2;

    int result = (Info->Mode == SM_EXT)
        ? lstrcmpiW(TypeName(a->yaml), TypeName(b->yaml))
        : lstrcmpiW(a->description.c_str(), b->description.c_str());

    if (result == 0)
        result = (a->index < b->index) ? -1 : (a->index > b->index ? 1 : 0);

    return result < 0 ? -1 : (result > 0 ? 1 : 0);
}

// F3 on a section (pseudo-folder) or on ".." shows its YAML fragment; F4 on any
// entry or on ".." edits it and writes the changes back to the file.
// Everything else is left to FAR.
intptr_t WINAPI ProcessPanelInputW(const ProcessPanelInputInfo* Info)
{
    if (!Info || !Info->hPanel)
        return FALSE;

    const INPUT_RECORD& rec = Info->Rec;

    if (rec.EventType != KEY_EVENT ||
        !rec.Event.KeyEvent.bKeyDown ||
        (rec.Event.KeyEvent.wVirtualKeyCode != VK_F3 &&
         rec.Event.KeyEvent.wVirtualKeyCode != VK_F4))
        return FALSE;

    const DWORD modifiers =
        LEFT_CTRL_PRESSED | RIGHT_CTRL_PRESSED |
        LEFT_ALT_PRESSED | RIGHT_ALT_PRESSED | SHIFT_PRESSED;

    if (rec.Event.KeyEvent.dwControlKeyState & modifiers)
        return FALSE;

    try
    {
        auto* panel = reinterpret_cast<YamlPanel*>(Info->hPanel);
        bool dotDot = false;
        TreeNode* node = CurrentItemNode(panel, Info->hPanel, &dotDot);

        // "..": the whole current section
        if (dotDot)
            node = panel->current;

        if (!node)
            return FALSE;

        if (rec.Event.KeyEvent.wVirtualKeyCode == VK_F4)
        {
            EditEntry(panel, Info->hPanel, node);
            return TRUE;
        }

        if (!IsContainer(node->yaml))
            return FALSE;                   // F3 on a value: FAR shows it

        OpenFragment(panel, node);
        return TRUE;
    }
    catch (const std::exception& e)
    {
        ShowMessage(ToWide(e.what()));
        return TRUE;
    }
    catch (...)
    {
        return FALSE;
    }
}

BOOL WINAPI DllMain(HINSTANCE, DWORD, LPVOID)
{
    return TRUE;
}

} // extern "C"
