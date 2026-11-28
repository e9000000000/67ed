#include "markdown.h"

#include <commctrl.h>
#include <objidl.h>
#include <propidl.h>
#include <gdiplus.h>

#include <algorithm>
#include <cctype>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "Scintilla.h"
#include "theme.h"
#include "util.h"

namespace markdown {
namespace {

using StyleByte = unsigned char;

StyleByte Byte(Style style) {
    return static_cast<StyleByte>(style);
}

std::string_view TrimLeft(std::string_view text) {
    while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
        text.remove_prefix(1);
    }
    return text;
}

std::string_view TrimRight(std::string_view text) {
    while (!text.empty() && (text.back() == ' ' || text.back() == '\t' || text.back() == '\r')) {
        text.remove_suffix(1);
    }
    return text;
}

std::string_view Trim(std::string_view text) {
    return TrimRight(TrimLeft(text));
}

bool StartsWith(std::string_view text, std::string_view prefix) {
    return text.size() >= prefix.size() && text.substr(0, prefix.size()) == prefix;
}

bool IsFence(std::string_view text) {
    return StartsWith(text, "```") || StartsWith(text, "~~~");
}

bool AllSame(std::string_view text, char ch, size_t minimum) {
    if (text.size() < minimum) {
        return false;
    }
    return std::all_of(text.begin(), text.end(), [ch](char c) { return c == ch; });
}

bool IsHorizontalRule(std::string_view text) {
    return AllSame(text, '-', 3) || AllSame(text, '*', 3) || AllSame(text, '_', 3);
}

struct Builder {
    std::string text;
    std::vector<unsigned char> styles;
    std::vector<Link> links;
    std::vector<ImageBlock> images;
    std::vector<CodeBlock> codeBlocks;
    std::vector<CodeSpan> codeSpans;
    std::vector<TableBlock> tables;

    void Append(std::string_view value, Style style) {
        text.append(value.data(), value.size());
        styles.insert(styles.end(), value.size(), Byte(style));
    }

    void Append(char value, Style style) {
        text.push_back(value);
        styles.push_back(Byte(style));
    }

    void Newline(Style style = Style::Text) {
        text.push_back('\n');
        styles.push_back(Byte(style));
    }
};

Style EmphasisStyle(Style base, bool bold, bool italic) {
    if (base == Style::H1 || base == Style::H2 || base == Style::H3 || base == Style::H4 ||
        base == Style::H5 || base == Style::H6) {
        return base;
    }
    if (bold && italic) {
        return Style::BoldItalic;
    }
    if (bold) {
        return Style::Bold;
    }
    if (italic) {
        return Style::Italic;
    }
    return base;
}

void AppendInline(Builder& out, std::string_view text, Style base, bool bold = false,
                  bool italic = false);

void AppendInline(Builder& out, std::string_view text, Style base, bool bold, bool italic) {
    size_t i = 0;
    while (i < text.size()) {
        const char ch = text[i];
        if (ch == '\\' && i + 1 < text.size()) {
            out.Append(text[i + 1], EmphasisStyle(base, bold, italic));
            i += 2;
            continue;
        }

        if (ch == '`') {
            const size_t close = text.find('`', i + 1);
            if (close != std::string_view::npos) {
                const size_t start = out.text.size();
                out.Append(' ', Style::Code);
                const std::string_view code = text.substr(i + 1, close - i - 1);
                out.Append(code, Style::Code);
                out.Append(' ', Style::Code);
                out.codeSpans.push_back(
                    {start, out.text.size(), std::string(code)});
                i = close + 1;
                continue;
            }
            out.Append(ch, EmphasisStyle(base, bold, italic));
            ++i;
            continue;
        }

        if (ch == '*' || ch == '_') {
            const char marker[2]{ch, ch};
            if (i + 1 < text.size() && text[i + 1] == ch) {
                const size_t close = text.find(std::string_view(marker, 2), i + 2);
                if (close != std::string_view::npos) {
                    AppendInline(out, text.substr(i + 2, close - i - 2), base, true, italic);
                    i = close + 2;
                    continue;
                }
            }
            const size_t close = text.find(ch, i + 1);
            if (close != std::string_view::npos) {
                AppendInline(out, text.substr(i + 1, close - i - 1), base, bold, true);
                i = close + 1;
                continue;
            }
            out.Append(ch, EmphasisStyle(base, bold, italic));
            ++i;
            continue;
        }

        if (ch == '!' && i + 1 < text.size() && text[i + 1] == '[') {
            const size_t closeBracket = text.find(']', i + 2);
            if (closeBracket != std::string_view::npos && closeBracket + 1 < text.size() &&
                text[closeBracket + 1] == '(') {
                const size_t closeParen = text.find(')', closeBracket + 2);
                if (closeParen != std::string_view::npos) {
                    const size_t start = out.text.size();
                    const std::string_view alt = text.substr(i + 2, closeBracket - i - 2);
                    out.Append("[image: ", Style::Link);
                    out.Append(alt.empty() ? std::string_view("image") : alt, Style::Link);
                    out.Append(']', Style::Link);
                    out.links.push_back({start, out.text.size() - start,
                                         std::string(text.substr(closeBracket + 2,
                                                                 closeParen - closeBracket - 2))});
                    i = closeParen + 1;
                    continue;
                }
            }
            out.Append(ch, EmphasisStyle(base, bold, italic));
            ++i;
            continue;
        }

        if (ch == '[') {
            const size_t closeBracket = text.find(']', i + 1);
            if (closeBracket != std::string_view::npos && closeBracket + 1 < text.size() &&
                text[closeBracket + 1] == '(') {
                const size_t closeParen = text.find(')', closeBracket + 2);
                if (closeParen != std::string_view::npos) {
                    std::string_view label = text.substr(i + 1, closeBracket - i - 1);
                    const std::string_view url =
                        text.substr(closeBracket + 2, closeParen - closeBracket - 2);
                    if (label.empty()) {
                        label = url;
                    }
                    const size_t start = out.text.size();
                    out.Append(label, Style::Link);
                    out.links.push_back(
                        {start, out.text.size() - start, std::string(url)});
                    i = closeParen + 1;
                    continue;
                }
            }
            out.Append(ch, EmphasisStyle(base, bold, italic));
            ++i;
            continue;
        }

        if (ch == '<') {
            const size_t close = text.find('>', i + 1);
            if (close != std::string_view::npos) {
                i = close + 1;
                continue;
            }
        }

        out.Append(ch, EmphasisStyle(base, bold, italic));
        ++i;
    }
}

// Split only unescaped pipes outside inline code; outside pipes are optional.
std::vector<std::string_view> TableCells(std::string_view line) {
    line = Trim(line);
    std::vector<std::string_view> cells;
    size_t start = 0;
    size_t codeTicks = 0;
    for (size_t i = 0; i < line.size(); ++i) {
        if (line[i] == '\\') {
            ++i;
        } else if (line[i] == '`') {
            size_t end = i + 1;
            while (end < line.size() && line[end] == '`') ++end;
            const size_t ticks = end - i;
            if (codeTicks == 0) codeTicks = ticks;
            else if (codeTicks == ticks) codeTicks = 0;
            i = end - 1;
        } else if (line[i] == '|' && codeTicks == 0) {
            cells.push_back(Trim(line.substr(start, i - start)));
            start = i + 1;
        }
    }
    cells.push_back(Trim(line.substr(start)));
    if (!line.empty() && line.front() == '|' && !cells.empty()) cells.erase(cells.begin());
    if (start == line.size() && !cells.empty()) cells.pop_back();
    return cells;
}

bool TableAlignment(std::string_view line, size_t columns, std::vector<int>& alignment) {
    const auto cells = TableCells(line);
    if (cells.size() != columns) return false;
    alignment.clear();
    for (auto cell : cells) {
        const bool left = !cell.empty() && cell.front() == ':';
        const bool right = !cell.empty() && cell.back() == ':';
        if (left) cell.remove_prefix(1);
        if (right && !cell.empty()) cell.remove_suffix(1);
        if (!AllSame(cell, '-', 3)) return false;
        alignment.push_back(right ? (left ? 0 : 1) : -1);
    }
    return true;
}

int CellWidth(const Builder& cell, size_t start, size_t end, const RenderOptions& options) {
    int width = 0;
    while (start < end) {
        size_t next = start + 1;
        while (next < end && cell.styles[next] == cell.styles[start]) ++next;
        const std::string_view run(cell.text.data() + start, next - start);
        if (options.measureText) {
            width += options.measureText(run, static_cast<Style>(cell.styles[start]));
        } else {
            for (unsigned char ch : run) {
                if ((ch & 0xC0) != 0x80) width += 7;
            }
        }
        start = next;
    }
    return width;
}

using CellPart = std::pair<size_t, size_t>;

std::vector<CellPart> WrapCell(const Builder& cell, int width, const RenderOptions& options) {
    std::vector<CellPart> parts;
    size_t start = 0;
    while (start < cell.text.size()) {
        size_t end = start;
        size_t space = std::string::npos;
        while (end < cell.text.size()) {
            size_t next = end + 1;
            while (next < cell.text.size() &&
                   (static_cast<unsigned char>(cell.text[next]) & 0xC0) == 0x80) ++next;
            if (end > start && CellWidth(cell, start, next, options) > width) break;
            if (cell.text[end] == ' ') space = end;
            end = next;
        }
        if (end < cell.text.size() && space != std::string::npos && space > start) end = space;
        parts.push_back({start, end});
        start = end;
        while (start < cell.text.size() && cell.text[start] == ' ') ++start;
    }
    if (parts.empty()) parts.push_back({0, 0});
    return parts;
}

void AppendTable(Builder& out, const std::vector<std::vector<std::string_view>>& rows,
                 const std::vector<int>& alignment, const RenderOptions& options) {
    const size_t columns = alignment.size();
    const int padding = std::max(1, options.tablePadding);
    std::vector<std::vector<Builder>> rendered(rows.size());
    std::vector<int> widths(columns, 1);
    for (size_t row = 0; row < rows.size(); ++row) {
        rendered[row].resize(columns);
        for (size_t col = 0; col < columns; ++col) {
            Builder& cell = rendered[row][col];
            if (col < rows[row].size()) {
                std::string text(rows[row][col]);
                std::replace(text.begin(), text.end(), '\t', ' ');
                AppendInline(cell, text, Style::Text);
            }
            for (unsigned char& style : cell.styles) {
                Style tableStyle = row == 0 ? Style::TableHeader : Style::Table;
                if (style == Byte(Style::Link)) tableStyle = Style::TableLink;
                else if (style == Byte(Style::Bold)) tableStyle = Style::TableHeader;
                else if (style == Byte(Style::Italic)) {
                    tableStyle = row == 0 ? Style::TableBoldItalic : Style::TableItalic;
                } else if (style == Byte(Style::BoldItalic)) tableStyle = Style::TableBoldItalic;
                style = Byte(tableStyle);
            }
            widths[col] = std::max(widths[col], CellWidth(cell, 0, cell.text.size(), options));
        }
    }
    // Keep short columns compact and share the remaining viewport between long columns.
    std::vector<size_t> order(columns);
    for (size_t col = 0; col < columns; ++col) order[col] = col;
    std::sort(order.begin(), order.end(), [&](size_t a, size_t b) { return widths[a] < widths[b]; });
    int remaining = std::max(static_cast<int>(columns),
                            options.maxImageWidth - static_cast<int>(columns) * padding * 2 - 2);
    for (size_t i = 0; i < columns; ++i) {
        int& width = widths[order[i]];
        width = std::min(width, remaining / static_cast<int>(columns - i));
        remaining -= width;
    }
    TableBlock table;
    table.start = out.text.size();
    for (int width : widths) table.widths.push_back(width + padding * 2);
    for (const auto& row : rendered) {
        std::vector<std::vector<CellPart>> parts(columns);
        size_t height = 1;
        for (size_t col = 0; col < columns; ++col) {
            parts[col] = WrapCell(row[col], widths[col], options);
            height = std::max(height, parts[col].size());
        }
        for (size_t line = 0; line < height; ++line) {
            TableLine tableLine;
            tableLine.position = out.text.size();
            int x = 0;
            for (size_t col = 0; col < columns; ++col) {
                const Builder& cell = row[col];
                const auto [start, end] = line < parts[col].size() ? parts[col][line] : CellPart{0, 0};
                const int gap = std::max(0, widths[col] - CellWidth(cell, start, end, options));
                tableLine.tabStops.push_back(x + padding +
                    (alignment[col] > 0 ? gap : alignment[col] == 0 ? gap / 2 : 0));
                out.Append('\t', Style::Table);
                const size_t offset = out.text.size();
                out.text.append(cell.text, start, end - start);
                out.styles.insert(out.styles.end(), cell.styles.begin() + start, cell.styles.begin() + end);
                for (const Link& link : cell.links) {
                    const size_t a = std::max(start, link.start);
                    const size_t b = std::min(end, link.start + link.length);
                    if (a < b) out.links.push_back({offset + a - start, b - a, link.url});
                }
                x += table.widths[col];
            }
            out.Newline(Style::Table);
            table.lines.push_back(std::move(tableLine));
        }
        table.rowEnds.push_back(out.text.size());
    }
    table.end = out.text.size();
    out.tables.push_back(std::move(table));
    out.Newline();
}

bool ParseImageLine(std::string_view text, std::string_view& alt, std::string_view& url) {
    text = Trim(text);
    if (!StartsWith(text, "![") || text.size() < 5 || text.back() != ')') {
        return false;
    }
    const size_t closeBracket = text.find(']');
    if (closeBracket == std::string_view::npos || closeBracket + 1 >= text.size() ||
        text[closeBracket + 1] != '(') {
        return false;
    }
    alt = text.substr(2, closeBracket - 2);
    url = text.substr(closeBracket + 2, text.size() - closeBracket - 3);
    const size_t space = url.find(' ');
    if (space != std::string_view::npos) {
        url = url.substr(0, space);
    }
    return !url.empty();
}

bool EnsureGdiplus() {
    static bool tried = false;
    static bool ready = false;
    if (!tried) {
        tried = true;
        Gdiplus::GdiplusStartupInput input;
        ULONG_PTR token = 0;
        ready = Gdiplus::GdiplusStartup(&token, &input, nullptr) == Gdiplus::Ok;
    }
    return ready;
}

std::wstring ResolveImagePath(std::string_view url, const std::wstring& baseDirectory) {
    if (StartsWith(url, "http://") || StartsWith(url, "https://") ||
        StartsWith(url, "data:")) {
        return {};
    }
    std::wstring path = Utf8ToWide(std::string(url));
    if (path.empty()) {
        return {};
    }
    std::replace(path.begin(), path.end(), L'/', L'\\');
    if ((path.size() >= 2 && path[1] == L':') ||
        (path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\') ||
        (!path.empty() && path[0] == L'\\')) {
        return path;
    }
    std::wstring root = baseDirectory;
    if (root.empty()) {
        wchar_t current[MAX_PATH]{};
        if (GetCurrentDirectoryW(MAX_PATH, current) > 0) {
            root = current;
        }
    }
    if (root.empty()) {
        return path;
    }
    if (root.back() != L'\\') {
        root.push_back(L'\\');
    }
    return root + path;
}

bool LoadImageSize(const std::wstring& path, int& width, int& height) {
    if (path.empty() || !EnsureGdiplus()) {
        return false;
    }
    Gdiplus::Image image(path.c_str());
    if (image.GetLastStatus() != Gdiplus::Ok) {
        return false;
    }
    width = static_cast<int>(image.GetWidth());
    height = static_cast<int>(image.GetHeight());
    return width > 0 && height > 0;
}

bool ParseHeading(std::string_view text, int& level, std::string_view& content) {
    size_t hashes = 0;
    while (hashes < text.size() && hashes < 6 && text[hashes] == '#') {
        ++hashes;
    }
    if (hashes == 0 || hashes >= text.size() ||
        (text[hashes] != ' ' && text[hashes] != '\t')) {
        return false;
    }
    level = static_cast<int>(hashes);
    content = Trim(text.substr(hashes + 1));
    while (!content.empty() && content.back() == '#') {
        content.remove_suffix(1);
    }
    content = TrimRight(content);
    return true;
}

Style HeadingStyle(int level) {
    switch (level) {
    case 1: return Style::H1;
    case 2: return Style::H2;
    case 3: return Style::H3;
    case 4: return Style::H4;
    case 5: return Style::H5;
    default: return Style::H6;
    }
}

void AppendHeading(Builder& out, std::string_view text, Style style) {
    AppendInline(out, Trim(text), style);
    out.Newline(style);
}

void AppendListPrefix(Builder& out, size_t indent, std::string_view prefix) {
    // Two columns of breathing room at the margin, plus source indentation.
    const size_t columns = std::min<size_t>(indent, 12) + 2;
    out.Append(std::string(columns, ' '), Style::Text);
    out.Append(prefix, Style::ListBullet);
}

}  // namespace

Document Render(std::string_view source, const RenderOptions& options) {
    Builder out;
    std::vector<std::string_view> lines;
    size_t start = 0;
    while (start <= source.size()) {
        const size_t end = source.find('\n', start);
        if (end == std::string_view::npos) {
            lines.push_back(source.substr(start));
            break;
        }
        lines.push_back(source.substr(start, end - start));
        start = end + 1;
    }

    size_t index = 0;
    // Skip YAML front matter.
    if (!lines.empty() && Trim(lines[0]) == "---") {
        for (size_t i = 1; i < lines.size(); ++i) {
            const std::string_view marker = Trim(lines[i]);
            if (marker == "---" || marker == "...") {
                index = i + 1;
                break;
            }
        }
    }

    bool inCode = false;
    size_t codeStart = 0;
    bool lastBlank = false;
    for (; index < lines.size(); ++index) {
        const std::string_view rawLine = lines[index];
        const std::string_view trimmed = Trim(rawLine);

        if (inCode) {
            if (IsFence(trimmed)) {
                inCode = false;
                out.Append(" ", Style::CodePad);
                out.Newline(Style::CodePad);
                out.codeBlocks.push_back({codeStart, out.text.size()});
            } else {
                out.Append("  ", Style::CodeBlock);
                out.Append(TrimRight(rawLine), Style::CodeBlock);
                out.Newline(Style::CodeBlock);
            }
            continue;
        }
        if (IsFence(trimmed)) {
            lastBlank = false;
            codeStart = out.text.size();
            out.Append(" ", Style::CodePad);
            out.Newline(Style::CodePad);
            inCode = true;
            continue;
        }
        if (trimmed.empty()) {
            if (!lastBlank) {
                out.Newline(Style::Blank);
            }
            lastBlank = true;
            continue;
        }
        lastBlank = false;

        if (index + 1 < lines.size() && trimmed.find('|') != std::string_view::npos) {
            const auto header = TableCells(trimmed);
            std::vector<int> alignment;
            if (!header.empty() && TableAlignment(lines[index + 1], header.size(), alignment)) {
                std::vector<std::vector<std::string_view>> rows{header};
                index += 2;
                while (index < lines.size() && !Trim(lines[index]).empty() &&
                       lines[index].find('|') != std::string_view::npos &&
                       !IsFence(Trim(lines[index]))) {
                    rows.push_back(TableCells(lines[index++]));
                }
                --index;
                AppendTable(out, rows, alignment, options);
                continue;
            }
        }

        // Setext heading: the next line underlines this one.
        if (index + 1 < lines.size()) {
            const std::string_view underline = Trim(lines[index + 1]);
            if (AllSame(underline, '=', 3)) {
                AppendHeading(out, trimmed, Style::H1);
                ++index;
                continue;
            }
            if (AllSame(underline, '-', 3)) {
                AppendHeading(out, trimmed, Style::H2);
                ++index;
                continue;
            }
        }

        if (IsHorizontalRule(trimmed)) {
            out.Append("\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500"
                       "\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500"
                       "\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500\u2500",
                       Style::Rule);
            out.Newline(Style::Rule);
            continue;
        }

        std::string_view imageAlt;
        std::string_view imageUrl;
        if (ParseImageLine(trimmed, imageAlt, imageUrl)) {
            const std::wstring path = ResolveImagePath(imageUrl, options.baseDirectory);
            int imageWidth = 0;
            int imageHeight = 0;
            if (!path.empty() && LoadImageSize(path, imageWidth, imageHeight)) {
                const int maxWidth = std::max(100, options.maxImageWidth);
                const int maxHeight = std::max(100, options.lineHeight * 40);
                if (imageWidth > maxWidth) {
                    imageHeight = std::max(1, imageHeight * maxWidth / imageWidth);
                    imageWidth = maxWidth;
                }
                if (imageHeight > maxHeight) {
                    imageWidth = std::max(1, imageWidth * maxHeight / imageHeight);
                    imageHeight = maxHeight;
                }
                const int lineHeight = std::max(1, options.lineHeight);
                const int reservedLines =
                    std::max(1, (imageHeight + lineHeight - 1) / lineHeight) + 1;
                const size_t position = out.text.size();
                out.Append(" ", Style::Text);
                out.Newline();
                for (int line = 1; line < reservedLines; ++line) {
                    out.Newline();
                }
                out.images.push_back({position, path, imageWidth, imageHeight});
                continue;
            }

            const size_t linkStart = out.text.size();
            out.Append("[image: ", Style::Link);
            out.Append(imageAlt.empty() ? std::string_view("image") : imageAlt, Style::Link);
            out.Append(']', Style::Link);
            out.links.push_back(
                {linkStart, out.text.size() - linkStart, std::string(imageUrl)});
            out.Newline();
            continue;
        }

        int headingLevel = 0;
        std::string_view headingText;
        if (ParseHeading(trimmed, headingLevel, headingText)) {
            AppendHeading(out, headingText, HeadingStyle(headingLevel));
            continue;
        }

        if (StartsWith(trimmed, ">")) {
            std::string_view quote = trimmed.substr(1);
            if (!quote.empty() && (quote.front() == ' ' || quote.front() == '\t')) {
                quote.remove_prefix(1);
            }
            out.Append("\u2502 ", Style::Quote);
            AppendInline(out, quote, Style::Quote);
            out.Newline(Style::Quote);
            continue;
        }

        size_t indent = 0;
        while (indent < rawLine.size() && indent < 12 &&
               (rawLine[indent] == ' ' || rawLine[indent] == '\t')) {
            indent += rawLine[indent] == '\t' ? 4 : 1;
        }
        std::string_view body = TrimLeft(rawLine);
        if (body.size() >= 2 && (body[0] == '-' || body[0] == '*' || body[0] == '+') &&
            (body[1] == ' ' || body[1] == '\t')) {
            AppendListPrefix(out, indent, "\u2022 ");
            AppendInline(out, TrimLeft(body.substr(2)), Style::Text);
            out.Newline();
            continue;
        }
        size_t digits = 0;
        while (digits < body.size() && std::isdigit(static_cast<unsigned char>(body[digits]))) {
            ++digits;
        }
        if (digits > 0 && digits + 1 < body.size() &&
            (body[digits] == '.' || body[digits] == ')') && body[digits + 1] == ' ') {
            AppendListPrefix(out, indent, body.substr(0, digits + 2));
            AppendInline(out, TrimLeft(body.substr(digits + 2)), Style::Text);
            out.Newline();
            continue;
        }

        AppendInline(out, TrimRight(rawLine), Style::Text);
        out.Newline();
    }

    if (inCode) {
        out.Append(" ", Style::CodePad);
        out.Newline(Style::CodePad);
        out.codeBlocks.push_back({codeStart, out.text.size()});
    }

    return {std::move(out.text), std::move(out.styles), std::move(out.links),
            std::move(out.images), std::move(out.codeBlocks), std::move(out.codeSpans), std::move(out.tables)};
}

namespace {

sptr_t S(HWND sci, unsigned int message, uptr_t wParam = 0, sptr_t lParam = 0) {
    return SendMessageW(sci, message, wParam, lParam);
}

void SetStyle(HWND sci, int style, COLORREF fore, COLORREF back, int size, bool bold,
              bool italic, bool underline) {
    S(sci, SCI_STYLESETFORE, style, fore);
    S(sci, SCI_STYLESETBACK, style, back);
    S(sci, SCI_STYLESETSIZE, style, size);
    S(sci, SCI_STYLESETBOLD, style, bold ? TRUE : FALSE);
    S(sci, SCI_STYLESETITALIC, style, italic ? TRUE : FALSE);
    S(sci, SCI_STYLESETUNDERLINE, style, underline ? TRUE : FALSE);
}

struct PreviewImage {
    sptr_t position = 0;
    int width = 0;
    int height = 0;
    std::unique_ptr<Gdiplus::Image> image;
};

struct PreviewState {
    std::vector<PreviewImage> images;
    std::vector<CodeBlock> codeBlocks;
    std::vector<CodeSpan> codeSpans;
    std::vector<TableBlock> tables;
};

std::unordered_map<HWND, PreviewState*> g_previewStates;
constexpr UINT_PTR kPreviewSubclass = 0x4D44;

Gdiplus::Color GdiColor(COLORREF color) {
    return Gdiplus::Color(255, GetRValue(color), GetGValue(color), GetBValue(color));
}

void AddRoundedRect(Gdiplus::GraphicsPath& path, const Gdiplus::RectF& rect, float radius) {
    const float r = std::min(radius, std::min(rect.Width, rect.Height) / 2.0f);
    if (r <= 0.0f) {
        path.AddRectangle(rect);
        return;
    }
    const float d = r * 2.0f;
    path.AddArc(rect.X, rect.Y, d, d, 180.0f, 90.0f);
    path.AddArc(rect.X + rect.Width - d, rect.Y, d, d, 270.0f, 90.0f);
    path.AddArc(rect.X + rect.Width - d, rect.Y + rect.Height - d, d, d, 0.0f, 90.0f);
    path.AddArc(rect.X, rect.Y + rect.Height - d, d, d, 90.0f, 90.0f);
    path.CloseFigure();
}

void DrawRoundedPanel(Gdiplus::Graphics& graphics, const Gdiplus::RectF& outer,
                      const Gdiplus::RectF& inner, float radius,
                      Gdiplus::SolidBrush& page, Gdiplus::Pen& border) {
    if (inner.Width <= 0.0f || inner.Height <= 0.0f) {
        return;
    }
    Gdiplus::GraphicsPath rounded;
    AddRoundedRect(rounded, inner, radius);
    Gdiplus::GraphicsPath mask;
    mask.SetFillMode(Gdiplus::FillModeAlternate);
    mask.AddRectangle(outer);
    mask.AddPath(&rounded, FALSE);
    graphics.FillPath(&page, &mask);
    graphics.DrawPath(&border, &rounded);
}

void DrawCodeDecorations(Gdiplus::Graphics& graphics, HDC dc, HWND hwnd,
                         const PreviewState& state) {
    if (state.codeBlocks.empty() && state.codeSpans.empty()) {
        return;
    }
    RECT client{};
    GetClientRect(hwnd, &client);
    const int left = static_cast<int>(SendMessageW(hwnd, SCI_GETMARGINWIDTHN, 0, 0));
    const int right =
        client.right - static_cast<int>(SendMessageW(hwnd, SCI_GETMARGINRIGHT, 0, 0));
    if (right <= left) {
        return;
    }
    const int dpi = theme::DpiOf(hwnd);
    Gdiplus::SolidBrush page(GdiColor(theme::kBg));
    Gdiplus::Pen border(GdiColor(theme::kBorder), 1.0f);

    char fontName[LF_FACESIZE]{};
    SendMessageW(hwnd, SCI_STYLEGETFONT, static_cast<WPARAM>(Style::Code),
                 reinterpret_cast<LPARAM>(fontName));
    const int fontSize =
        static_cast<int>(SendMessageW(hwnd, SCI_STYLEGETSIZE, static_cast<WPARAM>(Style::Code), 0));
    LOGFONTW logFont{};
    logFont.lfHeight = -MulDiv(fontSize, dpi, 72);
    logFont.lfWeight = FW_NORMAL;
    logFont.lfQuality = CLEARTYPE_QUALITY;
    MultiByteToWideChar(CP_UTF8, 0, fontName, -1, logFont.lfFaceName, LF_FACESIZE);
    HFONT font = CreateFontIndirectW(&logFont);
    HGDIOBJ previousFont = SelectObject(dc, font);
    TEXTMETRICW metrics{};
    GetTextMetricsW(dc, &metrics);

    const float blockRadius = static_cast<float>(theme::Scale(6, dpi));
    for (const CodeBlock& block : state.codeBlocks) {
        const int top = static_cast<int>(
            SendMessageW(hwnd, SCI_POINTYFROMPOSITION, 0,
                         static_cast<LPARAM>(block.start)));
        const int bottom = static_cast<int>(
            SendMessageW(hwnd, SCI_POINTYFROMPOSITION, 0,
                         static_cast<LPARAM>(block.end)));
        if (bottom <= top || bottom < 0 || top > client.bottom) {
            continue;
        }
        const Gdiplus::RectF rect(static_cast<float>(left), static_cast<float>(top),
                                  static_cast<float>(right - left),
                                  static_cast<float>(bottom - top));
        DrawRoundedPanel(graphics, rect, rect, blockRadius, page, border);
    }

    const float spanRadius = static_cast<float>(theme::Scale(4, dpi));
    const int padding = theme::Scale(2, dpi);
    for (const CodeSpan& span : state.codeSpans) {
        const int startLine = static_cast<int>(
            SendMessageW(hwnd, SCI_LINEFROMPOSITION, static_cast<WPARAM>(span.start), 0));
        const int endLine = static_cast<int>(
            SendMessageW(hwnd, SCI_LINEFROMPOSITION, static_cast<WPARAM>(span.end), 0));
        if (startLine != endLine) {
            continue;
        }
        const int top = static_cast<int>(
            SendMessageW(hwnd, SCI_POINTYFROMPOSITION, 0,
                         static_cast<LPARAM>(span.start)));
        const int endTop = static_cast<int>(
            SendMessageW(hwnd, SCI_POINTYFROMPOSITION, 0,
                         static_cast<LPARAM>(span.end)));
        const int startX = static_cast<int>(
            SendMessageW(hwnd, SCI_POINTXFROMPOSITION, 0,
                         static_cast<LPARAM>(span.start)));
        const int endX = static_cast<int>(
            SendMessageW(hwnd, SCI_POINTXFROMPOSITION, 0,
                         static_cast<LPARAM>(span.end)));
        if (top != endTop || endX <= startX) {
            continue;
        }
        const int lineHeight = static_cast<int>(
            SendMessageW(hwnd, SCI_TEXTHEIGHT, static_cast<WPARAM>(startLine), 0));
        if (lineHeight <= 0) {
            continue;
        }

        // Measure the actual ink of this span so the pill hugs the visible text
        // instead of the font's full ascent/descent cell.
        int inkTop = metrics.tmAscent - metrics.tmInternalLeading;
        int inkBottom = metrics.tmDescent;
        if (!span.text.empty()) {
            const std::wstring code = Utf8ToWide(span.text);
            int measuredTop = 0;
            int measuredBottom = 0;
            for (const wchar_t ch : code) {
                if (ch == L' ' || ch == L'\t') {
                    continue;
                }
                GLYPHMETRICS glyph{};
                MAT2 matrix{};
                matrix.eM11.value = 1;
                matrix.eM22.value = 1;
                if (GetGlyphOutlineW(dc, ch, GGO_METRICS, &glyph, 0, nullptr, &matrix) ==
                    GDI_ERROR) {
                    continue;
                }
                if (glyph.gmBlackBoxY > 0) {
                    measuredTop = std::max(measuredTop,
                                           static_cast<int>(glyph.gmptGlyphOrigin.y));
                    measuredBottom = std::max(
                        measuredBottom,
                        static_cast<int>(glyph.gmBlackBoxY) -
                            static_cast<int>(glyph.gmptGlyphOrigin.y));
                }
            }
            if (measuredTop > 0 || measuredBottom > 0) {
                inkTop = measuredTop;
                inkBottom = measuredBottom;
            }
        }

        const int baseline = top + metrics.tmAscent;
        int pillTop = baseline - inkTop - padding;
        int pillBottom = baseline + inkBottom + padding;
        pillTop = std::max(pillTop, top);
        pillBottom = std::min(pillBottom, top + lineHeight);
        if (pillBottom <= pillTop + 1) {
            continue;
        }

        const Gdiplus::RectF outer(static_cast<float>(startX), static_cast<float>(top),
                                   static_cast<float>(endX - startX),
                                   static_cast<float>(lineHeight));
        const Gdiplus::RectF inner(outer.X, static_cast<float>(pillTop), outer.Width,
                                   static_cast<float>(pillBottom - pillTop));
        DrawRoundedPanel(graphics, outer, inner, spanRadius, page, border);
    }

    SelectObject(dc, previousFont);
    DeleteObject(font);
}

void DrawPreviewDecorationsToDC(HWND hwnd, HDC dc) {
    const auto found = g_previewStates.find(hwnd);
    if (found == g_previewStates.end() || !dc) {
        return;
    }
    PreviewState& state = *found->second;
    if (state.images.empty() && state.codeBlocks.empty() && state.codeSpans.empty() && state.tables.empty()) {
        return;
    }
    Gdiplus::Graphics graphics(dc);
    graphics.SetCompositingMode(Gdiplus::CompositingModeSourceOver);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
    graphics.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);

    DrawCodeDecorations(graphics, dc, hwnd, state);

    Gdiplus::Pen border(GdiColor(theme::kBorder), 1.0f);
    graphics.SetSmoothingMode(Gdiplus::SmoothingModeNone);
    for (const TableBlock& table : state.tables) {
        const int left = static_cast<int>(S(hwnd, SCI_POINTXFROMPOSITION, 0, table.start));
        const int top = static_cast<int>(S(hwnd, SCI_POINTYFROMPOSITION, 0, table.start));
        const int bottom = static_cast<int>(S(hwnd, SCI_POINTYFROMPOSITION, 0, table.end));
        int right = left;
        for (int width : table.widths) right += width;
        graphics.DrawLine(&border, left, top, right, top);
        int x = left;
        graphics.DrawLine(&border, x, top, x, bottom);
        for (int width : table.widths) {
            x += width;
            graphics.DrawLine(&border, x, top, x, bottom);
        }
        for (size_t end : table.rowEnds) {
            const int y = static_cast<int>(S(hwnd, SCI_POINTYFROMPOSITION, 0, end));
            graphics.DrawLine(&border, left, y, right, y);
        }
    }

    for (const PreviewImage& item : state.images) {
        const int y = static_cast<int>(
            SendMessageW(hwnd, SCI_POINTYFROMPOSITION, 0,
                         static_cast<LPARAM>(item.position)));
        const int x = static_cast<int>(
            SendMessageW(hwnd, SCI_POINTXFROMPOSITION, 0,
                         static_cast<LPARAM>(item.position)));
        if (item.image) {
            graphics.DrawImage(item.image.get(), x, y, item.width, item.height);
        }
    }
}

void DrawPreviewDecorations(HWND hwnd) {
    HDC dc = GetDC(hwnd);
    if (!dc) {
        return;
    }
    DrawPreviewDecorationsToDC(hwnd, dc);
    ReleaseDC(hwnd, dc);
}

LRESULT CALLBACK PreviewSubclassProc(HWND hwnd, UINT message, WPARAM wParam, LPARAM lParam,
                                     UINT_PTR, DWORD_PTR) {
    if (message == WM_NCDESTROY) {
        const auto found = g_previewStates.find(hwnd);
        if (found != g_previewStates.end()) {
            delete found->second;
            g_previewStates.erase(found);
        }
    }
    const LRESULT result = DefSubclassProc(hwnd, message, wParam, lParam);
    if (message == WM_PAINT) {
        DrawPreviewDecorations(hwnd);
    } else if (message == WM_PRINTCLIENT) {
        DrawPreviewDecorationsToDC(hwnd, reinterpret_cast<HDC>(wParam));
    } else if (message == WM_VSCROLL || message == WM_HSCROLL ||
               message == WM_MOUSEWHEEL || message == WM_KEYDOWN) {
        InvalidateRect(hwnd, nullptr, FALSE);
    } else if (message == WM_NCDESTROY) {
        RemoveWindowSubclass(hwnd, PreviewSubclassProc, kPreviewSubclass);
    }
    return result;
}

void UpdatePreviewData(HWND sci, const std::vector<ImageBlock>& blocks,
                       const std::vector<CodeBlock>& codeBlocks,
                       const std::vector<CodeSpan>& codeSpans,
                       const std::vector<TableBlock>& tables) {
    auto found = g_previewStates.find(sci);
    if (found == g_previewStates.end()) {
        SetWindowSubclass(sci, PreviewSubclassProc, kPreviewSubclass, 0);
        found = g_previewStates.emplace(sci, new PreviewState()).first;
    }
    PreviewState& state = *found->second;
    state.images.clear();
    state.codeBlocks = codeBlocks;
    state.codeSpans = codeSpans;
    state.tables = tables;
    if (!EnsureGdiplus()) {
        return;
    }
    for (const ImageBlock& block : blocks) {
        auto image = std::make_unique<Gdiplus::Image>(block.path.c_str());
        if (image->GetLastStatus() != Gdiplus::Ok) {
            continue;
        }
        state.images.push_back({static_cast<sptr_t>(block.position), block.width,
                                block.height, std::move(image)});
    }
    InvalidateRect(sci, nullptr, FALSE);
}

}  // namespace

void RenderToScintilla(HWND sci, std::string_view source, std::vector<Link>* links,
                       const RenderOptions& renderOptions) {
    if (!sci) {
        return;
    }
    const sptr_t top = S(sci, SCI_GETFIRSTVISIBLELINE);
    const sptr_t topLine = S(sci, SCI_DOCLINEFROMVISIBLE, static_cast<uptr_t>(top));
    const sptr_t subLine = top - S(sci, SCI_VISIBLEFROMDOCLINE, static_cast<uptr_t>(topLine));
    size_t topPosition = static_cast<size_t>(S(sci, SCI_POSITIONFROMLINE, topLine));
    const size_t oldLength = static_cast<size_t>(S(sci, SCI_GETLENGTH));
    std::string previous(oldLength + 1, '\0');
    S(sci, SCI_GETTEXT, previous.size(), reinterpret_cast<sptr_t>(previous.data()));
    previous.resize(oldLength);

    RenderOptions options = renderOptions;
    RECT client{};
    GetClientRect(sci, &client);
    const int dpi = theme::DpiOf(sci);
    const int padding = theme::Scale(24, dpi);
    // An empty preview may not have its vertical scrollbar yet. Reserve its
    // width before laying out tables so the first render fits too.
    const int scrollbar = S(sci, SCI_GETVSCROLLBAR) != 0 &&
                                  (GetWindowLongPtrW(sci, GWL_STYLE) & WS_VSCROLL) == 0
                              ? GetSystemMetricsForDpi(SM_CXVSCROLL, dpi) : 0;
    options.maxImageWidth = std::max(100, static_cast<int>(client.right) - scrollbar - padding * 2);

    const std::string textFont = WideToUtf8(options.textFont);
    const std::string codeFont = WideToUtf8(options.codeFont);
    const int textSize = std::max(6, options.textSize);
    const int codeSize = std::max(6, options.codeSize);

    // Measure the preview with the interface font, not the editor font.
    S(sci, SCI_STYLESETFORE, STYLE_DEFAULT, theme::kText);
    S(sci, SCI_STYLESETBACK, STYLE_DEFAULT, theme::kBg);
    S(sci, SCI_STYLESETFONT, STYLE_DEFAULT, reinterpret_cast<sptr_t>(textFont.c_str()));
    S(sci, SCI_STYLESETSIZE, STYLE_DEFAULT, textSize);
    S(sci, SCI_STYLECLEARALL);
    options.lineHeight = std::max(1, static_cast<int>(S(sci, SCI_TEXTHEIGHT, 0, 0)));

    const auto style = [&](Style id, COLORREF fore, COLORREF back, int size, bool bold,
                           bool italic, bool underline = false) {
        SetStyle(sci, static_cast<int>(id), fore, back, size, bold, italic, underline);
    };
    style(Style::Text, theme::kText, theme::kBg, textSize, false, false);
    style(Style::H1, theme::kSyntaxHeader, theme::kBg, textSize, true, false);
    style(Style::H2, theme::kSyntaxHeader, theme::kBg, textSize, true, false);
    style(Style::H3, theme::kSyntaxHeader, theme::kBg, textSize, true, false);
    style(Style::H4, theme::kText, theme::kBg, textSize, true, false);
    style(Style::H5, theme::kText, theme::kBg, textSize, true, false);
    style(Style::H6, theme::kText, theme::kBg, textSize, true, false);
    style(Style::Bold, theme::kText, theme::kBg, textSize, true, false);
    style(Style::Italic, theme::kText, theme::kBg, textSize, false, true);
    style(Style::BoldItalic, theme::kText, theme::kBg, textSize, true, true);
    style(Style::Code, theme::kText, theme::kPanelAlt, codeSize, false, false);
    style(Style::CodeBlock, theme::kText, theme::kPanelAlt, codeSize, false, false);
    style(Style::CodePad, theme::kText, theme::kPanelAlt,
          std::max(2, codeSize / 3), false, false);
    style(Style::Link, theme::kSyntaxLink, theme::kBg, textSize, false, false, true);
    style(Style::Quote, theme::kSyntaxComment, theme::kBg, textSize, false, true);
    style(Style::ListBullet, theme::kSyntaxKeyword, theme::kBg, textSize, true, false);
    style(Style::Rule, theme::kTextFaint, theme::kBg, textSize, false, false);
    style(Style::Blank, theme::kText, theme::kBg, std::max(2, textSize / 2), false,
          false);

    style(Style::Table, theme::kText, theme::kBg, textSize, false, false);
    style(Style::TableHeader, theme::kText, theme::kBg, textSize, true, false);
    style(Style::TableItalic, theme::kText, theme::kBg, textSize, false, true);
    style(Style::TableBoldItalic, theme::kText, theme::kBg, textSize, true, true);
    style(Style::TableLink, theme::kSyntaxLink, theme::kBg, textSize, false, false, true);
    S(sci, SCI_STYLESETHOTSPOT, static_cast<int>(Style::TableLink), TRUE);

    const auto setFont = [&](Style id, const std::string& font) {
        S(sci, SCI_STYLESETFONT, static_cast<int>(id),
          reinterpret_cast<sptr_t>(font.c_str()));
    };
    for (int i = 0; i < static_cast<int>(Style::Count); ++i) {
        const Style id = static_cast<Style>(i);
        setFont(id, id == Style::Code || id == Style::CodeBlock ||
                            id == Style::CodePad
                       ? codeFont
                       : textFont);
    }
    S(sci, SCI_STYLESETHOTSPOT, static_cast<int>(Style::Link), TRUE);
    S(sci, SCI_STYLESETEOLFILLED, static_cast<int>(Style::CodeBlock), TRUE);
    S(sci, SCI_STYLESETEOLFILLED, static_cast<int>(Style::CodePad), TRUE);

    options.tablePadding = theme::Scale(8, dpi);
    options.measureText = [sci](std::string_view text, Style style) {
        const std::string run(text);
        return static_cast<int>(S(sci, SCI_TEXTWIDTH, static_cast<uptr_t>(style),
                                  reinterpret_cast<sptr_t>(run.c_str())));
    };
    Document document = Render(source, options);

    // A top and bottom spacer line keep the rendered text off the window edges.
    const size_t prefix =
        static_cast<size_t>(std::max(1, theme::Scale(16, dpi) / options.lineHeight));
    if (prefix > 0) {
        document.text.insert(0, prefix, '\n');
        document.styles.insert(document.styles.begin(), prefix, Byte(Style::Text));
        for (Link& link : document.links) {
            link.start += prefix;
        }
        for (ImageBlock& image : document.images) {
            image.position += prefix;
        }
        for (CodeBlock& block : document.codeBlocks) {
            block.start += prefix;
            block.end += prefix;
        }
        for (TableBlock& table : document.tables) {
            table.start += prefix;
            table.end += prefix;
            for (size_t& end : table.rowEnds) end += prefix;
            for (TableLine& line : table.lines) line.position += prefix;
        }
        for (CodeSpan& span : document.codeSpans) {
            span.start += prefix;
            span.end += prefix;
        }
    }
    document.text.push_back('\n');
    document.styles.push_back(Byte(Style::Text));

    if (links) {
        *links = document.links;
    }
    // Keep the same text at the top when an external edit inserts or removes
    // content before the viewport. Positions inside the changed range clamp to it.
    size_t prefixLength = 0;
    while (prefixLength < previous.size() && prefixLength < document.text.size() &&
           previous[prefixLength] == document.text[prefixLength]) ++prefixLength;
    size_t oldEnd = previous.size();
    size_t newEnd = document.text.size();
    while (oldEnd > prefixLength && newEnd > prefixLength &&
           previous[oldEnd - 1] == document.text[newEnd - 1]) {
        --oldEnd;
        --newEnd;
    }
    if (!previous.empty() && topPosition >= oldEnd) {
        topPosition = newEnd + topPosition - oldEnd;
    } else if (topPosition > prefixLength) {
        topPosition = prefixLength + std::min(topPosition - prefixLength, newEnd - prefixLength);
    }
    topPosition = std::min(topPosition, document.text.size());
    const bool wasReadOnly = S(sci, SCI_GETREADONLY) != 0;
    if (wasReadOnly) {
        S(sci, SCI_SETREADONLY, FALSE);
    }

    S(sci, SCI_SETREADONLY, FALSE);
    S(sci, SCI_SETUNDOCOLLECTION, FALSE);
    S(sci, SCI_CLEARALL);
    if (!document.text.empty()) {
        S(sci, SCI_ADDTEXT, document.text.size(),
          reinterpret_cast<sptr_t>(document.text.data()));
        if (!document.styles.empty()) {
            S(sci, SCI_STARTSTYLING, 0);
            S(sci, SCI_SETSTYLINGEX, document.styles.size(),
              reinterpret_cast<sptr_t>(document.styles.data()));
        }
    }
    for (const TableBlock& table : document.tables) {
        for (const TableLine& line : table.lines) {
            const uptr_t number = static_cast<uptr_t>(S(sci, SCI_LINEFROMPOSITION, line.position));
            S(sci, SCI_CLEARTABSTOPS, number);
            for (int stop : line.tabStops) S(sci, SCI_ADDTABSTOP, number, stop);
        }
    }
    S(sci, SCI_EMPTYUNDOBUFFER);
    S(sci, SCI_SETREADONLY, TRUE);
    S(sci, SCI_SETMARGINTYPEN, 0, SC_MARGIN_BACK);
    S(sci, SCI_SETMARGINWIDTHN, 0, padding);
    S(sci, SCI_SETMARGINBACKN, 0, theme::kBg);
    S(sci, SCI_SETMARGINSENSITIVEN, 0, FALSE);
    S(sci, SCI_SETMARGINRIGHT, static_cast<uptr_t>(padding));
    S(sci, SCI_SETWRAPMODE, SC_WRAP_WORD);
    S(sci, SCI_SETEXTRAASCENT, 0);
    S(sci, SCI_SETEXTRADESCENT, 0);
    S(sci, SCI_SETCARETSTYLE, CARETSTYLE_INVISIBLE);
    S(sci, SCI_SETCARETLINEVISIBLE, FALSE);
    S(sci, SCI_SETHSCROLLBAR, FALSE);
    S(sci, SCI_GOTOPOS, 0);
    UpdatePreviewData(sci, document.images, document.codeBlocks, document.codeSpans, document.tables);
    const sptr_t restoredLine = S(sci, SCI_LINEFROMPOSITION, topPosition);
    // Finish pending wrapping before restoring a document line and its wrapped
    // subline. Restoring a display-line number early lets the next paint move it.
    S(sci, SCI_ENSUREVISIBLE, static_cast<uptr_t>(S(sci, SCI_GETLINECOUNT) - 1));
    S(sci, SCI_SCROLLVERTICAL, static_cast<uptr_t>(restoredLine), subLine);
}

}  // namespace markdown
