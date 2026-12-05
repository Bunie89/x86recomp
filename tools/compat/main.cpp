#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iostream>
#include <iterator>
#include <map>
#include <span>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "runtime/hle/hle.h"

namespace {

using Bytes = std::span<const uint8_t>;
using Import = std::pair<std::string, std::string>;

[[noreturn]] void BadPe() { throw std::runtime_error("invalid or truncated PE import metadata"); }

template<class T>
T Read(Bytes bytes, size_t offset) {
  if (offset > bytes.size() || sizeof(T) > bytes.size() - offset) BadPe();
  T value;
  std::memcpy(&value, bytes.data() + offset, sizeof value);
  return value;
}

std::string Name(Bytes bytes) {
  const auto end = std::find(bytes.begin(), bytes.end(), 0);
  if (end == bytes.begin() || end == bytes.end()) BadPe();
  return {bytes.begin(), end};
}

// Read only file-backed PE metadata. Mapping an executable image and
// processing its relocations, exports, TLS, etc. isn't needed here.
class ImportReader {
 public:
  explicit ImportReader(Bytes file) : file_(file) {
    if (Read<uint16_t>(file, 0) != 0x5a4d) BadPe();
    const size_t pe = Read<uint32_t>(file, 0x3c);
    if (Read<uint32_t>(file, pe) != 0x4550) BadPe();
    const uint16_t machine = Read<uint16_t>(file, pe + 4);
    const auto section_count = Read<uint16_t>(file, pe + 6);
    const auto optional_size = Read<uint16_t>(file, pe + 20);
    const size_t optional_offset = pe + 24;
    if (optional_offset > file.size() || optional_size > file.size() - optional_offset) BadPe();
    const Bytes optional = file.subspan(optional_offset, optional_size);
    x64 = machine == 0x8664;
    if ((!x64 && machine != 0x14c) ||
        Read<uint16_t>(optional, 0) != (x64 ? 0x20b : 0x10b)) BadPe();
    headers_ = Read<uint32_t>(optional, 60);
    const size_t dirs = x64 ? 112 : 96;
    const uint32_t dir_count = Read<uint32_t>(optional, dirs - 4);
    if (dir_count > (optional.size() - dirs) / 8) BadPe();
    if (dir_count > 1) {
      imports_ = Read<uint32_t>(optional, dirs + 8);
      import_size_ = Read<uint32_t>(optional, dirs + 12);
    }
    has_delay_imports = dir_count > 13 && Read<uint32_t>(optional, dirs + 13 * 8) != 0;
    for (size_t i = 0; i < section_count; ++i) {
      const size_t offset = optional_offset + optional_size + 40 * i;
      const auto vsize = Read<uint32_t>(file, offset + 8);
      const auto rva = Read<uint32_t>(file, offset + 12);
      const auto raw_size = Read<uint32_t>(file, offset + 16);
      const auto raw = Read<uint32_t>(file, offset + 20);
      Read<uint32_t>(file, offset + 36);
      if (raw_size && (raw > file.size() || raw_size > file.size() - raw)) BadPe();
      sections_.push_back({rva, raw, vsize ? std::min(vsize, raw_size) : raw_size});
    }
  }

  std::vector<Import> Imports() const {
    if (!imports_ && !import_size_) return {};
    if (!imports_ || import_size_ < 20) BadPe();
    Bytes table = At(imports_);
    if (import_size_ > table.size()) BadPe();
    table = table.first(import_size_);
    std::vector<Import> result;
    for (size_t pos = 0; pos + 20 <= table.size(); pos += 20) {
      const auto lookup = Read<uint32_t>(table, pos);
      const auto name = Read<uint32_t>(table, pos + 12);
      const auto iat = Read<uint32_t>(table, pos + 16);
      if (!name && !lookup && !iat && !Read<uint64_t>(table, pos + 4)) return result;
      if (!name || !iat) BadPe();
      const auto dll = recomp::hle::NormaliseDll(Name(At(name)));
      const Bytes thunks = At(lookup ? lookup : iat);
      const size_t width = x64 ? 8 : 4;
      const uint64_t ordinal = x64 ? 1ull << 63 : 1ull << 31;
      for (size_t off = 0;; off += width) {
        const uint64_t v = x64 ? Read<uint64_t>(thunks, off) : Read<uint32_t>(thunks, off);
        if (!v) break;
        if (v & ordinal) {
          if (v & ~(ordinal | 0xffff)) BadPe();
          result.emplace_back(dll, "#" + std::to_string(v & 0xffff));
        } else {
          const Bytes hint_name = At(v);
          if (hint_name.size() < 3) BadPe();
          result.emplace_back(dll, Name(hint_name.subspan(2)));
        }
      }
    }
    BadPe();  // missing descriptor terminator
  }

  bool x64 = false;
  bool has_delay_imports = false;

 private:
  Bytes At(uint64_t rva) const {
    const auto header_end = std::min<size_t>(headers_, file_.size());
    if (rva < header_end) return file_.subspan(size_t(rva), header_end - size_t(rva));
    for (const auto& section : sections_) {
      const uint64_t offset = rva - section.rva;
      if (rva >= section.rva && offset < section.size)
        return file_.subspan(section.raw + size_t(offset), section.size - size_t(offset));
    }
    BadPe();
  }

  struct Section { uint32_t rva, raw, size; };
  std::vector<Section> sections_;
  Bytes file_;
  uint32_t headers_, imports_ = 0, import_size_ = 0;
};

std::map<Import, std::string> ReadManifest(const char* path) {
  std::ifstream file(path, std::ios::binary);
  std::string line;
  auto next_line = [&] {
    if (!std::getline(file, line)) return false;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return true;
  };
  if (!next_line() || line != "recomp-hle-manifest\t1")
    throw std::runtime_error("invalid HLE manifest header");
  std::map<Import, std::string> manifest;
  while (next_line()) {
    std::istringstream row(line);
    std::string dll, name, status, companion;
    if (!std::getline(row, dll, '\t') || !std::getline(row, name, '\t') ||
        !std::getline(row, status, '\t') || row.eof() || dll.empty() ||
        dll != recomp::hle::NormaliseDll(dll) ||
        (name.empty() ? status != "provided-only"
                      : status != "declared" && status != "data" && status != "companion-data" &&
                            status != "handler-x86" && status != "handler-x86-x64"))
      throw std::runtime_error("invalid HLE manifest row");
    std::getline(row, companion);
    if (companion.find('\t') != std::string::npos)
      throw std::runtime_error("invalid HLE manifest row");
    if (!manifest.emplace(Import{dll, name}, status).second)
      throw std::runtime_error("duplicate HLE manifest row");
  }
  if (file.bad()) throw std::runtime_error("could not read HLE manifest");
  return manifest;
}

void JsonString(std::ostream& out, std::string_view text) {
  constexpr char hex[] = "0123456789abcdef";
  out << '"';
  for (unsigned char ch : text) {
    if (ch == '"' || ch == '\\') out << '\\' << char(ch);
    else if (ch < 0x20 || ch >= 0x7f)
      out << "\\u00" << hex[ch >> 4] << hex[ch & 15];
    else out << char(ch);
  }
  out << '"';
}

struct Site {
  std::string address, detail;
};

struct Diagnostics {
  std::vector<Site> unsupported, indirect;
};

Diagnostics ReadDiagnostics(const char* path) {
  std::ifstream file(path);
  std::string line;
  auto next_line = [&] {
    if (!std::getline(file, line)) return false;
    if (!line.empty() && line.back() == '\r') line.pop_back();
    return true;
  };
  if (!next_line() || line != "recomp-lift-diagnostics\t1")
    throw std::runtime_error("invalid lift diagnostics header");
  Diagnostics result;
  while (next_line()) {
    std::istringstream row(line);
    std::string kind;
    Site site;
    if (!std::getline(row, kind, '\t') || !std::getline(row, site.address, '\t') ||
        !std::getline(row, site.detail) || site.detail.empty() ||
        !site.address.starts_with("0x") ||
        site.address.size() < 3 || site.address.size() > 18 ||
        site.address.find_first_not_of("0123456789abcdef", 2) != std::string::npos ||
        site.detail.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789_-") !=
            std::string::npos ||
        (kind != "unsupported" && kind != "indirect"))
      throw std::runtime_error("invalid lift diagnostics row");
    auto& sites = kind == "unsupported" ? result.unsupported : result.indirect;
    sites.push_back(std::move(site));
  }
  if (file.bad()) throw std::runtime_error("could not read lift diagnostics");
  return result;
}

void ReportSites(const char* key, const char* detail_key,
                 const std::vector<Site>& sites, bool json) {
  if (json) std::cout << ",\"" << key << "\":[";
  else std::cout << key << " (" << sites.size() << "):\n";
  bool first = true;
  for (const auto& site : sites) {
    if (json) {
      if (!first) std::cout << ',';
      first = false;
      std::cout << "{\"va\":";
      JsonString(std::cout, site.address);
      std::cout << ",\"" << detail_key << "\":";
      JsonString(std::cout, site.detail);
      std::cout << '}';
    } else {
      std::cout << "  " << site.address << '\t' << site.detail << '\n';
    }
  }
  if (json) std::cout << ']';
}

int Report(const char* exe, const char* manifest_path, const char* diagnostics_path,
           bool json) {
  const auto manifest = ReadManifest(manifest_path);
  const auto diagnostics = diagnostics_path ? ReadDiagnostics(diagnostics_path)
                                            : Diagnostics{};
  std::ifstream file(exe, std::ios::binary);
  if (!file) throw std::runtime_error(std::string("cannot open ") + exe);
  const std::vector<uint8_t> bytes((std::istreambuf_iterator<char>(file)), {});
  const ImportReader reader(bytes);
  size_t missing = 0;
  const auto imports = reader.Imports();
  if (json)
    std::cout << "{\"version\":1,\"architecture\":\"" << (reader.x64 ? "amd64" : "i386")
              << "\",\"has_delay_imports\":" << std::boolalpha << reader.has_delay_imports
              << ",\"imports\":[";
  else
    std::cout << (reader.x64 ? "PE32+ (AMD64)" : "PE32 (i386)") << '\n';
  bool first = true;
  for (const auto& import : imports) {
    const auto it = manifest.find(import);
    const std::string status = it == manifest.end() ? "missing" : it->second;
    const bool available = status == "data" || status == "handler-x86-x64" ||
                           (!reader.x64 && status == "handler-x86");
    if (!available) ++missing;
    if (json) {
      if (!first) std::cout << ',';
      first = false;
      std::cout << "{\"dll\":";
      JsonString(std::cout, import.first);
      std::cout << ",\"name\":";
      JsonString(std::cout, import.second);
      std::cout << ",\"registration\":";
      JsonString(std::cout, status);
      std::cout << ",\"available\":" << available << '}';
    } else {
      std::cout << import.first << '!' << import.second << '\t' << status << '\n';
    }
  }
  if (json) {
    std::cout << "],\"static_import_count\":" << imports.size()
              << ",\"unavailable_count\":" << missing;
  } else {
    std::cout << imports.size() << " static imports, " << missing
              << " without a compatible registration\n";
    if (reader.has_delay_imports) std::cout << "Delay imports present; not analyzed\n";
  }
  if (diagnostics_path) {
    if (json) std::cout << ",\"lift_diagnostics_image_verified\":false";
    else std::cout << "Lift diagnostics: image identity not verified\n";
    ReportSites("unsupported_instructions", "mnemonic", diagnostics.unsupported, json);
    ReportSites("unresolved_indirect_jumps", "kind", diagnostics.indirect, json);
  }
  if (json) std::cout << "}\n";
  return missing || !diagnostics.unsupported.empty() ? 1 : 0;
}

}  // namespace

int main(int argc, char** argv) {
  try {
    if (argc == 3 && std::string_view(argv[1]) == "--write-hle-manifest") {
      std::string error;
      if (recomp::hle::WriteManifest(argv[2], error)) return 0;
      throw std::runtime_error(error);
    }
    if (argc >= 5 && std::string_view(argv[1]) == "--exe" &&
        std::string_view(argv[3]) == "--hle-manifest") {
      bool json = false;
      const char* diagnostics = nullptr;
      for (int i = 5; i < argc; ++i) {
        const std::string_view flag = argv[i];
        if (flag == "--json" && !json) json = true;
        else if (flag == "--lift-diagnostics" && !diagnostics && i + 1 < argc)
          diagnostics = argv[++i];
        else throw std::runtime_error("invalid report option");
      }
      return Report(argv[2], argv[4], diagnostics, json);
    }
    std::cerr << "Usage: recomp_compat --write-hle-manifest FILE\n"
                 "       recomp_compat --exe PE --hle-manifest FILE "
                 "[--lift-diagnostics FILE] [--json]\n";
  } catch (const std::exception& e) {
    std::cerr << "recomp_compat: " << e.what() << '\n';
  }
  return 2;
}
