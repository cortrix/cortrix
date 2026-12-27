#pragma once
#include <string>

namespace cortrix {

namespace doc_title_detail {
inline std::string Trim(const std::string& s) {
    const char* ws = " \t\r\n\f\v";
    const auto b = s.find_first_not_of(ws);
    if (b == std::string::npos) return {};
    const auto e = s.find_last_not_of(ws);
    return s.substr(b, e - b + 1);
}
}  // namespace doc_title_detail

/// The title of a document row when it is a real one. Empty when the stored title is
/// blank, or only repeats the file name (the whole source path, or its last segment
/// split on '/' and '\'). Case-sensitive. Shared by the list, the query path and the
/// pipeline so they agree on what "has a title" means.
inline std::string RealDocTitle(const std::string& stored_title,
                                const std::string& source_path) {
    const std::string title = doc_title_detail::Trim(stored_title);
    if (title.empty()) return {};
    if (title == source_path) return {};
    const auto cut = source_path.find_last_of("/\\");
    const std::string last =
        cut == std::string::npos ? source_path : source_path.substr(cut + 1);
    if (title == last) return {};
    return title;
}

/// A file name without its last extension: "report.pdf" -> "report". A name with no dot,
/// or only a leading one (".gitignore"), is returned unchanged. The doc-level full-text
/// index uses this as the title of a document that has none.
inline std::string FilenameStem(const std::string& filename) {
    const auto dot = filename.find_last_of('.');
    if (dot == std::string::npos || dot == 0) return filename;
    return filename.substr(0, dot);
}

/// FilenameStem of the last segment of a path (split on '/' and '\').
inline std::string PathStem(const std::string& path) {
    const auto cut = path.find_last_of("/\\");
    return FilenameStem(cut == std::string::npos ? path : path.substr(cut + 1));
}

}  // namespace cortrix
