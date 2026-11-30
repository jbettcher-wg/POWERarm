// SPDX-License-Identifier: MIT
#include "Common/ArgumentLoader.h"
#include "Common/Config.h"
#include "Common/JSONPool.h"

#include <FEXCore/Config/Config.h>
#include <FEXCore/fextl/fmt.h>
#include <FEXCore/fextl/map.h>
#include <FEXCore/fextl/string.h>
#include <FEXCore/fextl/vector.h>
#include <FEXCore/Utils/Allocator.h>
#include <FEXCore/Utils/FileLoading.h>
#include <FEXCore/Utils/WildcardMatcher.h>
#include <FEXHeaderUtils/Filesystem.h>
#include <FEXHeaderUtils/SymlinkChecks.h>
#include <cstdio>
#include <cstring>
#include <unistd.h>
#include <fmt/format.h>
#include <functional>
#ifndef _WIN32
#include <linux/limits.h>
#include <pwd.h>
#endif
#include <optional>
#include <utility>
#include <tiny-json.h>

#include <range/v3/view/split.hpp>
#include <range/v3/view/transform.hpp>

namespace FEX::Config {
static constexpr std::pair<std::string_view, FEXCore::Config::ConfigOption> ConfigLookup[] {
#define OPT_BASE(type, group, enum, json, default) {#json, FEXCore::Config::ConfigOption::CONFIG_##enum},
#include <FEXCore/Config/ConfigValues.inl>
};

// The string-array options. These are encoded in a config file as a REPEATED
// key -- SaveLayerToJSON writes one json_str per element -- so a duplicate key
// is load-bearing for exactly these three and a mistake for everything else.
static constexpr std::string_view StrArrayOptionNames[] {
#define OPT_STRARRAY(group, enum, json, default) #json,
#include <FEXCore/Config/ConfigValues.inl>
};

namespace JSON {
  // Strict JSON validation, run on the file's bytes before tiny-json gets them.
  //
  // 19f05bc10 made an unparseable config print the path and exit 1 instead of
  // dumping core, and left a note: tiny-json is lenient, so that only covered
  // the case where the parser gives up. It does not give up on the cases that
  // actually lose settings. Measured against the vendored parser:
  //
  //   {"Config":{"RootFS":"m2" "VSXClasses":"1"}}   missing comma   accepted
  //   {"Config":{"RootFS":"m2","VSXClasses":"1",}}  trailing comma  accepted
  //   {"Config":{"RootFS":"m2",,"VSXClasses":"1"}}  doubled comma   accepted
  //   {"Config":{"RootFS":"m2"}} and more text      trailing junk   accepted
  //   {"Config":{"RootFS":"m2"}},"VSXClasses":"1"}  stray brace     VSXClasses GONE
  //
  // objValue() treats a comma as a pure separator (`if (*ptr == ',') { ++ptr;
  // continue; }`), which is the first four. The fifth is the dangerous one: the
  // parser returns the moment the top-level object closes, so everything after
  // a brace in the wrong place is discarded without a word. That is the same
  // failure as the trailing comma that dropped RootFS, recorded in HANDOVER.md.
  //
  // Nothing in the tree needs the leniency. The only config file POWERarm ships
  // is the one packaging/archpower/PKGBUILD writes; SaveLayerToJSON's writer
  // strips its own trailing commas (json_objClose and json_end both do);
  // README.md, docs/ENV_REFERENCE.md and docs/powerarm/APPS-TUI-DESIGN.md show
  // strict JSON; and CMakeLists.txt already reads this very file with CMake's
  // strict string(JSON) parser to find GUEST_ROOTFS.
  struct SyntaxError {
    size_t Offset {};
    std::string_view Expected {};
  };

  struct StrictJSON {
    std::string_view Text;
    size_t Pos {};

    // Config files are two or three levels deep. The cap is here so a hand-held
    // file of nothing but '[' cannot run this recursion off the stack.
    static constexpr size_t MaxDepth = 32;

    std::optional<SyntaxError> Validate() {
      if (Text.starts_with("\xEF\xBB\xBF")) {
        return SyntaxError {0, "no UTF-8 byte order mark (JSON does not allow one)"};
      }

      SkipBlank();
      // tiny-json only accepts an object at the top level, so say that here
      // rather than report something confusing from further in.
      if (Peek() != '{') {
        return SyntaxError {Pos, "'{': a config file has to be a JSON object"};
      }
      if (auto Error = Value(0)) {
        return Error;
      }
      SkipBlank();
      if (Pos != Text.size()) {
        return SyntaxError {Pos, "end of file: there is more text after the closing '}'"};
      }
      return std::nullopt;
    }

  private:
    char Peek() const {
      return Pos < Text.size() ? Text[Pos] : '\0';
    }

    void SkipBlank() {
      while (Pos < Text.size()) {
        const char C = Text[Pos];
        if (C == ' ' || C == '\t' || C == '\n' || C == '\r') {
          ++Pos;
        } else {
          break;
        }
      }
    }

    bool Literal(std::string_view Word) {
      if (Text.substr(Pos).starts_with(Word)) {
        Pos += Word.size();
        return true;
      }
      return false;
    }

    std::optional<SyntaxError> String() {
      // Caller has checked for the opening quote.
      ++Pos;
      for (;;) {
        if (Pos >= Text.size()) {
          return SyntaxError {Pos, "a closing '\"': the string is never terminated"};
        }
        const unsigned char C = static_cast<unsigned char>(Text[Pos]);
        if (C == '"') {
          ++Pos;
          return std::nullopt;
        }
        if (C < 0x20) {
          return SyntaxError {Pos, "a printable character: a raw control character inside a string has to be escaped"};
        }
        if (C != '\\') {
          ++Pos;
          continue;
        }
        ++Pos;
        if (Pos >= Text.size()) {
          return SyntaxError {Pos, "an escape character after '\\'"};
        }
        const char Escape = Text[Pos];
        if (Escape == 'u') {
          ++Pos;
          for (int i = 0; i < 4; ++i) {
            if (Pos >= Text.size() || !std::isxdigit(static_cast<unsigned char>(Text[Pos]))) {
              return SyntaxError {Pos, "four hexadecimal digits after '\\u'"};
            }
            ++Pos;
          }
          continue;
        }
        if (Escape != '"' && Escape != '\\' && Escape != '/' && Escape != 'b' && Escape != 'f' && Escape != 'n' && Escape != 'r' && Escape != 't') {
          return SyntaxError {Pos, "one of \" \\ / b f n r t u after a backslash"};
        }
        ++Pos;
      }
    }

    std::optional<SyntaxError> Number() {
      const size_t Start = Pos;
      if (Peek() == '-') {
        ++Pos;
      }
      if (Peek() == '0') {
        ++Pos;
      } else if (Peek() >= '1' && Peek() <= '9') {
        while (Peek() >= '0' && Peek() <= '9') {
          ++Pos;
        }
      } else {
        return SyntaxError {Start, "a value: a string, number, object, array, true, false or null"};
      }
      if (Peek() == '.') {
        ++Pos;
        if (!(Peek() >= '0' && Peek() <= '9')) {
          return SyntaxError {Pos, "a digit after the decimal point"};
        }
        while (Peek() >= '0' && Peek() <= '9') {
          ++Pos;
        }
      }
      if (Peek() == 'e' || Peek() == 'E') {
        ++Pos;
        if (Peek() == '+' || Peek() == '-') {
          ++Pos;
        }
        if (!(Peek() >= '0' && Peek() <= '9')) {
          return SyntaxError {Pos, "a digit in the exponent"};
        }
        while (Peek() >= '0' && Peek() <= '9') {
          ++Pos;
        }
      }
      return std::nullopt;
    }

    std::optional<SyntaxError> Object(size_t Depth) {
      ++Pos; // '{'
      SkipBlank();
      if (Peek() == '}') {
        ++Pos;
        return std::nullopt;
      }
      for (;;) {
        SkipBlank();
        // This is where a trailing comma lands: the separator was accepted and
        // a key has to follow it.
        if (Peek() != '"') {
          return SyntaxError {Pos, "a quoted key"};
        }
        if (auto Error = String()) {
          return Error;
        }
        SkipBlank();
        if (Peek() != ':') {
          return SyntaxError {Pos, "':' after the key"};
        }
        ++Pos;
        SkipBlank();
        if (auto Error = Value(Depth + 1)) {
          return Error;
        }
        SkipBlank();
        if (Peek() == ',') {
          ++Pos;
          continue;
        }
        if (Peek() == '}') {
          ++Pos;
          return std::nullopt;
        }
        // A missing comma lands here, and so does a stray '}' earlier in the
        // file having closed this object too soon.
        return SyntaxError {Pos, "',' or '}'"};
      }
    }

    std::optional<SyntaxError> Array(size_t Depth) {
      ++Pos; // '['
      SkipBlank();
      if (Peek() == ']') {
        ++Pos;
        return std::nullopt;
      }
      for (;;) {
        SkipBlank();
        if (auto Error = Value(Depth + 1)) {
          return Error;
        }
        SkipBlank();
        if (Peek() == ',') {
          ++Pos;
          continue;
        }
        if (Peek() == ']') {
          ++Pos;
          return std::nullopt;
        }
        return SyntaxError {Pos, "',' or ']'"};
      }
    }

    std::optional<SyntaxError> Value(size_t Depth) {
      if (Depth >= MaxDepth) {
        return SyntaxError {Pos, "fewer than 32 levels of nesting"};
      }
      switch (Peek()) {
      case '{': return Object(Depth);
      case '[': return Array(Depth);
      case '"': return String();
      case 't': return Literal("true") ? std::nullopt : std::optional<SyntaxError> {SyntaxError {Pos, "'true'"}};
      case 'f': return Literal("false") ? std::nullopt : std::optional<SyntaxError> {SyntaxError {Pos, "'false'"}};
      case 'n': return Literal("null") ? std::nullopt : std::optional<SyntaxError> {SyntaxError {Pos, "'null'"}};
      default: return Number();
      }
    }
  };

  // Everything below reports against the file and stops. Partially applying a
  // config is the failure being fixed, so there is no "carry on with the rest".
  static void PrintRejection(const fextl::string& File, std::string_view Detail) {
    fextl::fmt::print(stderr, "POWERarm: config file '{}' cannot be applied, so none of it is being applied.\n", File);
    fextl::fmt::print(stderr, "          {}\n", Detail);
    fextl::fmt::print(stderr, "          Fix the file or move it aside; POWERarm will not start until it is right.\n");
    fflush(stderr);
    _exit(1);
  }

  // Point at the offending byte the way a compiler does: line, column, the line
  // itself and a caret. A byte offset alone is useless for finding a stray
  // brace by eye.
  static void PrintSyntaxRejection(const fextl::string& File, std::string_view Text, const SyntaxError& Error) {
    const size_t Offset = std::min(Error.Offset, Text.size());
    const size_t PrecedingNewline = Offset ? Text.rfind('\n', Offset - 1) : std::string_view::npos;
    const size_t LineStart = PrecedingNewline == std::string_view::npos ? 0 : PrecedingNewline + 1;
    const size_t FollowingNewline = Text.find('\n', Offset);
    const size_t LineEnd = FollowingNewline == std::string_view::npos ? Text.size() : FollowingNewline;
    const size_t Line = std::count(Text.begin(), Text.begin() + Offset, '\n') + 1;
    const size_t Column = Offset - LineStart + 1;

    fextl::fmt::print(stderr, "POWERarm: config file '{}' is not valid JSON, so none of it is being applied.\n", File);
    fextl::fmt::print(stderr, "          Line {}, column {}: expected {}\n", Line, Column, Error.Expected);
    if (LineEnd > LineStart) {
      fextl::fmt::print(stderr, "            {}\n", Text.substr(LineStart, LineEnd - LineStart));
      fextl::fmt::print(stderr, "            {}^\n", fextl::string(Column - 1, ' '));
    }
    fextl::fmt::print(stderr, "          Fix the file or move it aside; POWERarm will not start until it parses.\n");
    fflush(stderr);
    _exit(1);
  }

  static bool IsKnownOption(std::string_view Name) {
    for (const auto& [OptionName, Option] : ConfigLookup) {
      if (OptionName == Name) {
        return true;
      }
    }
    return false;
  }

  static bool IsStrArrayOption(std::string_view Name) {
    for (const auto OptionName : StrArrayOptionNames) {
      if (OptionName == Name) {
        return true;
      }
    }
    return false;
  }

  static std::string_view TypeName(jsonType_t Type) {
    switch (Type) {
    case JSON_OBJ: return "an object";
    case JSON_ARRAY: return "an array";
    case JSON_TEXT: return "a string";
    case JSON_BOOLEAN: return "a bare true/false";
    case JSON_INTEGER:
    case JSON_REAL: return "a bare number";
    case JSON_NULL: return "null";
    }
    return "an unknown kind of value";
  }

  // Every key in an option block has to name an option and carry a string
  // value. A strict parse cannot catch either of these: `{"Config":{...},
  // "VSXClasses":"1"}` and `{"Config":{"MaxInst":50000}}` are both valid JSON
  // and both silently drop the setting -- the first because the option is not
  // in the "Config" block at all, the second because json_getValue returns
  // nullptr for a non-string and the loader used to log once and `return`,
  // abandoning every option after it in the block.
  static void ValidateOptionBlock(const fextl::string& File, std::string_view BlockName, const json_t* Block) {
    if (json_getType(Block) != JSON_OBJ) {
      PrintRejection(File, fextl::fmt::format("{} has to be a JSON object, but it is {}.", BlockName, TypeName(json_getType(Block))));
    }

    for (const json_t* Item = json_getChild(Block); Item != nullptr; Item = json_getSibling(Item)) {
      const std::string_view Name {json_getName(Item) ?: ""};

      if (!IsKnownOption(Name)) {
        PrintRejection(File, fextl::fmt::format("'{}' in {} is not a POWERarm config option, so it would never be applied.", Name, BlockName));
      }

      if (json_getType(Item) != JSON_TEXT) {
        PrintRejection(File, fextl::fmt::format("'{}' in {} is {}; an option value has to be a JSON string, e.g. \"1\" and not 1.", Name,
                                                BlockName, TypeName(json_getType(Item))));
      }

      // A repeated key is how a string-array option carries more than one
      // element, and a mistake anywhere else -- tiny-json keeps both and the
      // loader applies both, so the last one silently wins.
      if (IsStrArrayOption(Name)) {
        continue;
      }
      for (const json_t* Earlier = json_getChild(Block); Earlier != Item; Earlier = json_getSibling(Earlier)) {
        if (Name == std::string_view {json_getName(Earlier) ?: ""}) {
          PrintRejection(File, fextl::fmt::format("'{}' is set more than once in {}; only the last one would take effect.", Name, BlockName));
        }
      }
    }
  }

  static void ValidateConfigDocument(const fextl::string& File, const json_t* Document) {
    for (const json_t* Section = json_getChild(Document); Section != nullptr; Section = json_getSibling(Section)) {
      const std::string_view Name {json_getName(Section) ?: ""};

      if (Name != "Config" && Name != "AppOverrides" && Name != "ThunksDB") {
        // The overwhelmingly likely cause is a brace in the wrong place that
        // left an option outside the "Config" block, so say so.
        PrintRejection(File, fextl::fmt::format("'{}' is at the top level, where the only keys are \"Config\", \"AppOverrides\" and "
                                                "\"ThunksDB\". An option has to be inside the \"Config\" block to be applied.",
                                                Name));
      }

      for (const json_t* Earlier = json_getChild(Document); Earlier != Section; Earlier = json_getSibling(Earlier)) {
        if (Name == std::string_view {json_getName(Earlier) ?: ""}) {
          PrintRejection(File, fextl::fmt::format("'{}' appears more than once at the top level.", Name));
        }
      }

      if (Name == "Config") {
        ValidateOptionBlock(File, "the \"Config\" block", Section);
      } else if (Name == "AppOverrides") {
        if (json_getType(Section) != JSON_OBJ) {
          PrintRejection(File, fextl::fmt::format("\"AppOverrides\" has to be a JSON object, but it is {}.", TypeName(json_getType(Section))));
        }
        // Every block, not just the one matching this program: a typo in a
        // block for some other binary is still a setting that will never apply,
        // and it is better found now than the next time that binary is run.
        for (const json_t* App = json_getChild(Section); App != nullptr; App = json_getSibling(App)) {
          ValidateOptionBlock(File, fextl::fmt::format("the \"AppOverrides\" block for '{}'", json_getName(App) ?: ""), App);
        }
      }
      // "ThunksDB" is a different schema -- library names with integer values,
      // read by json_getInteger -- so only the syntax check above applies to it.
    }
  }

  static void LoadJSonConfig(const fextl::string& Config, std::optional<fextl::string> AppName,
                             std::function<void(const char* Name, const char* ConfigString)> Func) {
    fextl::vector<char> Data;
    if (!FEXCore::FileLoading::LoadFile(Data, Config)) {
      return;
    }

    // Before tiny-json, which mutates the buffer as it parses. An empty file
    // falls through to the !json branch below, which already handles it.
    if (!Data.empty()) {
      const std::string_view Text {Data.data(), Data.size()};
      StrictJSON Strict {Text};
      if (auto Error = Strict.Validate()) {
        PrintSyntaxRejection(Config, Text, *Error);
      }
    }

    FEX::JSON::JsonAllocator Pool {};
    const json_t* json = FEX::JSON::CreateJSON(Data, Pool);

    if (!json) {
      // A config file that does not parse used to reach ERROR_AND_DIE_FMT, which
      // routes to FEXCore::Assert::ForcedAssert: SIGTRAP and a core dump, named
      // after whatever guest happened to be starting. With binfmt_misc
      // registered that is EVERY aarch64 launch on the machine dying that way,
      // with nothing anywhere saying which file is wrong -- one stray character
      // in this file and the only evidence is `core.cat`.
      //
      // Deliberately not "warn and carry on with defaults": a file that does not
      // parse is a file whose RootFS line is not being applied either, and
      // silently running a guest against the wrong rootfs is the OTHER failure
      // this same file has already produced (a trailing comma, which parsed as
      // nothing and dropped RootFS without a word).
      fextl::fmt::print(stderr, "POWERarm: config file '{}' is not valid JSON, so none of it is being applied.\n", Config);
      fextl::fmt::print(stderr, "          Fix the file or move it aside; POWERarm will not start until it parses.\n");
      fflush(stderr);
      _exit(1);
    }

    // Valid JSON is not the same as an applicable config: an option one brace
    // out of place is still valid JSON and is still silently ignored.
    ValidateConfigDocument(Config, json);

    const json_t* ConfigList = json_getProperty(json, "Config");

    if (!ConfigList) {
      // This is a non-error if the configuration file exists but no Config section
      return;
    }

    fextl::vector<const json_t*> ConfigBlocks;
    ConfigBlocks.push_back(ConfigList);

    if (AppName) {
      const json_t* OverrideList = json_getProperty(json, "AppOverrides");
      if (OverrideList) {
        for (const json_t* Item = json_getChild(OverrideList); Item != nullptr; Item = json_getSibling(Item)) {
          const char* AppPattern = json_getName(Item);

          // Find the first match, then break
          if (FEXCore::Utils::Wildcard::Matches(AppPattern, *AppName)) {
            ConfigBlocks.push_back(Item);
            break;
          }
        }
      }
    }

    for (auto ConfigBlock : ConfigBlocks) {
      for (const json_t* ConfigItem = json_getChild(ConfigBlock); ConfigItem != nullptr; ConfigItem = json_getSibling(ConfigItem)) {
        const char* ConfigName = json_getName(ConfigItem);
        const char* ConfigString = json_getValue(ConfigItem);

        if (!ConfigString) {
          // ValidateConfigDocument rejects every non-string value before this
          // point, so reaching here means the two disagree. It used to log once
          // and `return`, abandoning every option after it in the block.
          PrintRejection(Config, fextl::fmt::format("'{}' has no string value.", ConfigName ?: ""));
        }
        Func(ConfigName, ConfigString);
      }
    }
  }
} // namespace JSON

// Every bool-typed option. Both loaders store an option's value as a raw string
// and leave the conversion to a later GetConv<bool>, which is far away from the
// file or the environment variable that set it, so the check that can name the
// source has to happen here.
static constexpr FEXCore::Config::ConfigOption BoolConfigOptions[] {
#define OPT_BOOL(group, enum, json, default) FEXCore::Config::ConfigOption::CONFIG_##enum,
#include <FEXCore/Config/ConfigValues.inl>
};

static bool IsBoolOption(FEXCore::Config::ConfigOption Option) {
  for (const auto BoolOption : BoolConfigOptions) {
    if (BoolOption == Option) {
      return true;
    }
  }
  return false;
}

// Shared by the JSON loader and the environment loader. They do not share a
// code path -- MapNameToOption walks a parsed JSON object, EnvLoader::Load walks
// envp -- so both call this, and `Source` is whatever the user would have to go
// and edit: a config file path or an environment variable name.
static void ValidateOptionValue(FEXCore::Config::ConfigOption Option, std::string_view OptionName, std::string_view Value, std::string_view Source) {
  if (!IsBoolOption(Option)) {
    return;
  }

  if (FEXCore::Config::ParseBool(Value).has_value()) {
    return;
  }

  // Not "warn and carry on with the default", for the same reason 19f05bc10
  // gave for an unparseable file: a value that cannot be applied is a value the
  // user asked for and is not getting, and a config that cannot be fully
  // applied must not be partially applied in silence.
  fextl::fmt::print(stderr, "POWERarm: '{}' is a boolean option and '{}' is not a boolean value, so it is not being applied.\n", OptionName, Value);
  fextl::fmt::print(stderr, "          Set by: {}\n", Source);
  fextl::fmt::print(stderr, "          Accepted values: {}.\n", FEXCore::Config::BoolAcceptedValues);
  fextl::fmt::print(stderr, "          POWERarm will not start with a setting it cannot apply.\n");
  fflush(stderr);
  _exit(1);
}

static char* SaveLayerToJSON(char* JsonBuffer, const FEXCore::Config::Layer* Layer) {
  JsonBuffer = json_objOpen(JsonBuffer, "Config");
  for (auto& it : Layer->GetOptionMap()) {
    std::string_view Name {};
    for (auto& name_it : ConfigLookup) {
      if (name_it.second == it.first) {
        Name = name_it.first;
        break;
      }
    }
    if (std::holds_alternative<fextl::string>(it.second)) {
      JsonBuffer = json_str(JsonBuffer, Name.data(), std::get<fextl::string>(it.second).c_str());
    } else if (std::holds_alternative<FEXCore::Config::StringArrayType>(it.second)) {
      for (auto& var : std::get<FEXCore::Config::StringArrayType>(it.second)) {
        JsonBuffer = json_str(JsonBuffer, Name.data(), var.c_str());
      }
    } else {
      LogMan::Msg::AFmt("Trying to store config with pre-converted type");
    }
  }
  return json_objClose(JsonBuffer);
}

void SaveLayerToJSON(const fextl::string& Filename, const FEXCore::Config::Layer* Layer, const fextl::unordered_map<fextl::string, bool>& HostLibs) {
  char Buffer[4096];
  char* Dest {};
  Dest = json_objOpen(Buffer, nullptr);

  Dest = SaveLayerToJSON(Dest, Layer);

  Dest = json_objOpen(Dest, "ThunksDB");
  for (auto& [Name, Enabled] : HostLibs) {
    Dest = json_int(Dest, Name.c_str(), Enabled);
  }
  Dest = json_objClose(Dest);

  Dest = json_objClose(Dest);
  json_end(Dest);

  LogMan::Throw::AFmt(Dest <= std::end(Buffer), "Exceeded JSON buffer size");

  auto File = FEXCore::File::File(Filename.c_str(),
                                  FEXCore::File::FileModes::WRITE | FEXCore::File::FileModes::CREATE | FEXCore::File::FileModes::TRUNCATE);

  if (File.IsValid()) {
    File.Write(Buffer, strlen(Buffer));
  }
}

void SaveLayerToJSON(const fextl::string& Filename, const FEXCore::Config::Layer* Layer) {
  fextl::unordered_map<fextl::string, bool> HostLibsDB;

  // Load existing ThunksDB entry to persist it
  {
    fextl::vector<char> FileData;
    if (!FEXCore::FileLoading::LoadFile(FileData, Filename)) {
      goto WriteConfig;
    }

    // Find bounds of previously existing Config entry (if any)
    FEX::JSON::JsonAllocator Pool {};
    const json_t* json = FEX::JSON::CreateJSON(FileData, Pool);
    if (!json) {
      goto WriteConfig;
    }

    const json_t* ThunksDB = json_getProperty(json, "ThunksDB");
    if (!ThunksDB) {
      goto WriteConfig;
    }

    for (const json_t* Item = json_getChild(ThunksDB); Item != nullptr; Item = json_getSibling(Item)) {
      HostLibsDB.emplace(json_getName(Item), (json_getInteger(Item) != 0));
    }
  }

WriteConfig:
  SaveLayerToJSON(Filename, Layer, HostLibsDB);
}

// Application loaders
class OptionMapper : public FEXCore::Config::Layer {
public:
  explicit OptionMapper(FEXCore::Config::LayerType Layer);

protected:
  void MapNameToOption(const char* ConfigName, const char* ConfigString);
  void SetCurrentConfigFile(const fextl::string& Filename) {
    CurrentConfigFile = Filename;
  }
  fextl::string CurrentConfigFile;
};

class MainLoader final : public OptionMapper {
public:
  explicit MainLoader(FEXCore::Config::LayerType Type, std::optional<fextl::string> AppName = std::nullopt);
  explicit MainLoader(fextl::string ConfigFile, std::optional<fextl::string> AppName = std::nullopt);
  explicit MainLoader(FEXCore::Config::LayerType Type, std::string_view ConfigFile);

  void Load() override;

private:
  std::optional<fextl::string> AppName;
  fextl::string Config;
};

class AppLoader final : public OptionMapper {
public:
  explicit AppLoader(const fextl::string& AppName, FEXCore::Config::LayerType Type);
  void Load();

private:
  const fextl::string AppName;
  fextl::string Config;
};

class EnvLoader final : public FEXCore::Config::Layer {
public:
  explicit EnvLoader(char* const _envp[]);
  void Load() override;

private:
  char* const* envp;
};

OptionMapper::OptionMapper(FEXCore::Config::LayerType Layer)
  : FEXCore::Config::Layer(Layer) {}

void OptionMapper::MapNameToOption(const char* ConfigName, const char* ConfigString) {
  std::optional<FEXCore::Config::ConfigOption> KeyOptionValue;
  for (auto& it : ConfigLookup) {
    if (it.first != ConfigName) {
      continue;
    }

    KeyOptionValue = it.second;
    break;
  }

  if (!KeyOptionValue.has_value()) {
    LogMan::Msg::IFmt("Unknown configuration option '{}' in JSON config file '{}'", ConfigName, CurrentConfigFile);
    return;
  }

  const auto KeyOption = *KeyOptionValue;
  const auto KeyName = std::string_view(ConfigName);
  const auto Value_View = std::string_view(ConfigString);
  ValidateOptionValue(KeyOption, KeyName, Value_View, CurrentConfigFile);
#define JSONLOADER
#include <FEXCore/Config/ConfigOptions.inl>
}

MainLoader::MainLoader(FEXCore::Config::LayerType Type, std::optional<fextl::string> AppName)
  : OptionMapper(Type)
  , AppName {AppName}
  , Config {FEXCore::Config::GetConfigFileLocation(Type == FEXCore::Config::LayerType::LAYER_GLOBAL_MAIN)} {}

MainLoader::MainLoader(fextl::string ConfigFile, std::optional<fextl::string> AppName)
  : OptionMapper(FEXCore::Config::LayerType::LAYER_MAIN)
  , AppName {AppName}
  , Config {std::move(ConfigFile)} {}


MainLoader::MainLoader(FEXCore::Config::LayerType Type, std::string_view ConfigFile)
  : OptionMapper(Type)
  , Config {ConfigFile} {}

void MainLoader::Load() {
  SetCurrentConfigFile(Config);
  JSON::LoadJSonConfig(Config, AppName, [this](const char* Name, const char* ConfigString) { MapNameToOption(Name, ConfigString); });
}

AppLoader::AppLoader(const fextl::string& AppName, FEXCore::Config::LayerType Type)
  : OptionMapper(Type)
  , AppName {AppName} {
  const bool Global = Type == FEXCore::Config::LayerType::LAYER_GLOBAL_STEAM_APP || Type == FEXCore::Config::LayerType::LAYER_GLOBAL_APP;
  Config = FEXCore::Config::GetApplicationConfig(AppName, Global);
  if (Global && !FHU::Filesystem::Exists(Config)) {
    char SelfBuf[PATH_MAX];
    const ssize_t Len = ::readlink("/proc/self/exe", SelfBuf, sizeof(SelfBuf));
    if (Len > 0) {
      std::string_view SelfView {SelfBuf, static_cast<size_t>(Len)};
      const auto BinSlash = SelfView.find_last_of('/');
      if (BinSlash != std::string_view::npos && BinSlash > 0) {
        const auto PrefixSlash = SelfView.substr(0, BinSlash).find_last_of('/');
        if (PrefixSlash != std::string_view::npos) {
          auto SiblingConfig = fextl::fmt::format("{}/Data/AppConfig/{}.json", SelfView.substr(0, PrefixSlash), AppName);
          if (FHU::Filesystem::Exists(SiblingConfig)) {
            Config = std::move(SiblingConfig);
          }
        }
      }
    }
  }

  // Immediately load so we can reload the meta layer
  Load();
}

void AppLoader::Load() {
  SetCurrentConfigFile(Config);
  JSON::LoadJSonConfig(Config, AppName, [this](const char* Name, const char* ConfigString) { MapNameToOption(Name, ConfigString); });
}

EnvLoader::EnvLoader(char* const _envp[])
  : FEXCore::Config::Layer(FEXCore::Config::LayerType::LAYER_ENVIRONMENT)
  , envp {_envp} {}

void EnvLoader::Load() {
  using EnvMapType = fextl::unordered_map<std::string_view, fextl::string>;
  EnvMapType EnvMap;

  for (const char* const* pvar = envp; pvar && *pvar; pvar++) {
    std::string_view Var(*pvar);

    ///< All POWERarm environment variables start with POWERARM_ENV_PREFIX
    if (!Var.starts_with(POWERARM_ENV_PREFIX)) {
      continue;
    }

    size_t pos = Var.rfind('=');
    if (fextl::string::npos == pos) {
      continue;
    }

    std::string_view Key = Var.substr(0, pos);
    std::string_view Value_View {Var.substr(pos + 1)};
    std::optional<fextl::string> Value;

#define ENVLOADER
#include <FEXCore/Config/ConfigOptions.inl>

    if (Value) {
      EnvMap.insert_or_assign(Key, std::move(*Value));
    } else {
      EnvMap.insert_or_assign(Key, Value_View);
    }
  }

  auto GetVar = [](const EnvMapType& EnvMap, std::string_view id) -> std::optional<std::string_view> {
    const auto EnvEntry = EnvMap.find(id);
    if (EnvEntry != EnvMap.end()) {
      return EnvEntry->second;
    }

    // If envp[] was empty, search using std::getenv()
    const char* vs = std::getenv(id.data());
    if (vs) {
      return vs;
    } else {
      return std::nullopt;
    }
  };

  std::optional<std::string_view> Value;

  // Walk all the environment options and corresponding config option.
#define OPT_BASE(type, group, enum, json, default)                                                               \
  Value = GetVar(EnvMap, POWERARM_ENV_PREFIX #enum);                                                             \
  if (Value.has_value()) {                                                                                       \
    ValidateOptionValue(FEXCore::Config::ConfigOption::CONFIG_##enum, #json, *Value, POWERARM_ENV_PREFIX #enum); \
    Set(FEXCore::Config::ConfigOption::CONFIG_##enum, *Value);                                                   \
  }
#define OPT_STRARRAY(group, enum, json, default) \
  Value = GetVar(EnvMap, POWERARM_ENV_PREFIX #enum);          \
  if (Value.has_value()) AppendStrArrayValue(FEXCore::Config::ConfigOption::CONFIG_##enum, *Value);

#include <FEXCore/Config/ConfigValues.inl>
}

fextl::unique_ptr<FEXCore::Config::Layer> CreateGlobalMainLayer() {
  return fextl::make_unique<MainLoader>(FEXCore::Config::LayerType::LAYER_GLOBAL_MAIN);
}

fextl::unique_ptr<FEXCore::Config::Layer> CreateMainLayer(const fextl::string* File, std::optional<fextl::string> AppName) {
  if (File) {
    return fextl::make_unique<MainLoader>(*File, std::move(AppName));
  } else {
    return fextl::make_unique<MainLoader>(FEXCore::Config::LayerType::LAYER_MAIN, std::move(AppName));
  }
}

fextl::unique_ptr<FEXCore::Config::Layer> CreateUserOverrideLayer(std::string_view AppConfig) {
  return fextl::make_unique<MainLoader>(FEXCore::Config::LayerType::LAYER_USER_OVERRIDE, AppConfig);
}

fextl::unique_ptr<FEXCore::Config::Layer> CreateAppLayer(const fextl::string& Filename, FEXCore::Config::LayerType Type) {
  return fextl::make_unique<AppLoader>(Filename, Type);
}

fextl::unique_ptr<FEXCore::Config::Layer> CreateEnvironmentLayer(char* const _envp[]) {
  return fextl::make_unique<EnvLoader>(_envp);
}

fextl::string RecoverGuestProgramFilename(fextl::string Program, bool ExecFDInterp, int ProgramFDFromEnv) {
  // If executed with a FEX FD then the Program argument might be empty.
  // In this case we need to scan the FD node to recover the application binary that exists on disk.
  // Only do this if the Program argument is empty, since we would prefer the application's expectation
  // of application name.
  if (ProgramFDFromEnv != -1 && Program.empty()) {
    // Get the `dev` node of the execveat fd string.
    Program = fextl::fmt::format("/dev/fd/{}", ProgramFDFromEnv);
  }

  // If we were provided a relative path then we need to canonicalize it to become absolute.
  // If the program name isn't resolved to an absolute path then glibc breaks inside it's `_dl_get_origin` function.
  // This is because we rewrite `/proc/self/exe` to the absolute program path calculated in here.
  if (!Program.starts_with('/')) {
    char ExistsTempPath[PATH_MAX];
    char* RealPath = FHU::Filesystem::Absolute(Program.c_str(), ExistsTempPath);
    if (RealPath) {
      Program = RealPath;
    }
  }

  // If FEX was invoked through an FD path (either binfmt_misc or execveat) then we need to check the
  // Program to see if it is a symlink to find the real path.
  //
  // binfmt_misc: Arg[0] is actually the execve `pathname` argument or `/dev/fd/<FD>` path
  //   - `pathname` with execve (See Side Note)
  //   - FD path with execveat and FD doesn't have an existing file on the disk
  //
  // ProgramFDFromEnv: Arg[0] is Application provided data or `/dev/fd/<FD>` from above fix-up.
  //   - execveat was either passed no arguments (argv=NULL) or the first argument is an empty string (argv[0]="").
  //   - FD path with execveat and FD doesn't have an existing file on the disk
  //
  // Side Note:
  //  The `execve` syscall doesn't take an FD but binfmt_misc will give FEX an FD to execute still.
  //  Arg[0] will always contain the `pathname` argument provided to execve.
  //  It does not resolve symlinks, and it does not convert the path to absolute.
  //
  // Examples:
  //  - Regular execve. Application must exist on disk.
  //    execve binfmt_misc args layout:   `FEX <Path provided to execve pathname> <user provided argv[0]> <user provided argv[n]>...`
  //  - Regular execveat with FD. FD is backed by application on disk.
  //    execveat binfmt_misc args layout: `FEX <Path provided to execve pathname> <user provided argv[0]> <user provided argv[n]>...`
  //  - Regular execveat with FD. FD points to file on disk that has been deleted.
  //    execveat binfmt_misc args layout: `FEX /dev/fd/<FD> <user provided argv[0]> <user provided argv[n]>...`
#ifndef _WIN32
  if (ExecFDInterp || ProgramFDFromEnv != -1) {
    // Only in the case that FEX is executing an FD will the program argument potentially be a symlink.
    // This symlink will be in the style of `/dev/fd/<FD>`.
    //
    // If the argument /is/ a symlink then resolve its path to get the original application name.
    if (FHU::Symlinks::IsSymlink(Program)) {
      char Filename[PATH_MAX];
      auto SymlinkPath = FHU::Symlinks::ResolveSymlink(Program, Filename);
      if (SymlinkPath.starts_with('/')) {
        // This file was executed through an FD.
        // Remove the ` (deleted)` text if the file was deleted after the fact.
        // Otherwise just get the symlink without the deleted text.
        return fextl::string {SymlinkPath.substr(0, SymlinkPath.rfind(" (deleted)"))};
      }
    }
  }
#endif

  return Program;
}

ApplicationNames GetApplicationNames(const fextl::vector<fextl::string>& Args, bool ExecFDInterp, int ProgramFDFromEnv) {
  if (Args.empty()) {
    // Early exit if we weren't passed an argument
    return {};
  }

  fextl::string Program {};
  fextl::string ProgramName {};

  Program = RecoverGuestProgramFilename(Args[0], ExecFDInterp, ProgramFDFromEnv);

  bool Wine = false;
  for (size_t CurrentProgramNameIndex = 0; CurrentProgramNameIndex < Args.size(); ++CurrentProgramNameIndex) {
    auto CurrentProgramName = FHU::Filesystem::GetFilename(Args[CurrentProgramNameIndex]);

    if (CurrentProgramName == "wine-preloader" || CurrentProgramName == "wine64-preloader") {
      // Wine preloader is required to be in the format of `wine-preloader <wine executable>`
      // The preloader doesn't execve the executable, instead maps it directly itself
      // Skip the next argument since we know it is wine (potentially with custom wine executable name)
      ++CurrentProgramNameIndex;
      Wine = true;
    } else if (CurrentProgramName == "wine" || CurrentProgramName == "wine64") {
      // Next argument, this isn't the program we want
      //
      // If we are running wine or wine64 then we should check the next argument for the application name instead.
      // wine will change the active program name with `setprogname` or `prctl(PR_SET_NAME`.
      // Since FEX needs this data far earlier than libraries we need a different check.
      Wine = true;
    } else {
      if (Wine == true) {
        // If this was path separated with '\' then we need to check that.
        auto WinSeparator = CurrentProgramName.find_last_of('\\');
        if (WinSeparator != CurrentProgramName.npos) {
          // Used windows separators
          CurrentProgramName = CurrentProgramName.substr(WinSeparator + 1);
        }
      }

      ProgramName = std::move(CurrentProgramName);

      // Past any wine program names
      break;
    }
  }

  return ApplicationNames {std::move(Program), std::move(ProgramName)};
}

void LoadConfig(fextl::string ProgramName, char** const envp, const PortableInformation& PortableInfo) {
  const bool IsPortable = PortableInfo.IsPortable;
  FEX::Config::InitializeConfigs(PortableInfo);
  FEXCore::Config::Initialize();
  if (!IsPortable) {
    FEXCore::Config::AddLayer(CreateGlobalMainLayer());
  }
  FEXCore::Config::AddLayer(CreateMainLayer(nullptr, ProgramName.empty() ? std::nullopt : std::optional {ProgramName}));

  if (!ProgramName.empty()) {
    if (!IsPortable) {
      FEXCore::Config::AddLayer(CreateAppLayer(ProgramName, FEXCore::Config::LayerType::LAYER_GLOBAL_APP));
    }
    FEXCore::Config::AddLayer(CreateAppLayer(ProgramName, FEXCore::Config::LayerType::LAYER_LOCAL_APP));

    auto SteamID = getenv("SteamAppId");
    if (SteamID) {
      // If a SteamID exists then let's search for Steam application configs as well.
      // We want to key off both the SteamAppId number /and/ the executable since we may not want to thunk all binaries.
      fextl::string SteamAppName = fextl::fmt::format("Steam_{}_{}", SteamID, ProgramName);
      if (!IsPortable) {
        FEXCore::Config::AddLayer(CreateAppLayer(SteamAppName, FEXCore::Config::LayerType::LAYER_GLOBAL_STEAM_APP));
      }
      FEXCore::Config::AddLayer(CreateAppLayer(SteamAppName, FEXCore::Config::LayerType::LAYER_LOCAL_STEAM_APP));
    }
  }

  const char* AppConfig = getenv("FEX_APP_CONFIG");
  if (AppConfig) {
    fextl::string AppConfigStr = AppConfig;
    if (IsPortable && FHU::Filesystem::IsRelative(AppConfig)) {
      AppConfigStr = PortableInfo.InterpreterPath + AppConfigStr;
    }

    if (FHU::Filesystem::Exists(AppConfigStr)) {
      FEXCore::Config::AddLayer(CreateUserOverrideLayer(AppConfigStr));
    }
  }

  FEXCore::Config::AddLayer(CreateEnvironmentLayer(envp));
  FEXCore::Config::Load();
}

#ifndef _WIN32
fextl::string FindUserHomeThroughUID() {
  // `getpwuid` allocates memory, parse `/etc/passwd` manually.
  // Format is trivial: `<name>:<password hash>:<uid>:<gid>:<comment>:<home>:<shell>`

  fextl::vector<char> Data;
  if (!FEXCore::FileLoading::LoadFile(Data, "/etc/passwd")) {
    return {};
  }

  auto to_string_view = [](auto rng) {
    return std::string_view(&*rng.begin(), ranges::distance(rng));
  };

  const auto uid = geteuid();

  for (const auto entry : ranges::views::split(Data, '\n') | ranges::views::transform(to_string_view)) {
    const auto elements = ranges::views::split(entry, ':') | ranges::views::transform(to_string_view);
    // Reject bad entries.
    if (std::distance(elements.begin(), elements.end()) != 7) {
      continue;
    }

    auto iter = elements.begin();
    ++iter; // name
    ++iter; // password hash
    ++iter; // comment
    // uid
    const auto uid_s = *iter;
    ++iter;
    ++iter; // gid
    // home
    const auto home_s = *iter;
    ++iter;
    ++iter; // shell

    uint64_t element_uid;
    auto Results = std::from_chars(uid_s.begin(), uid_s.end(), element_uid, 10);

    // Error parsing.
    if (Results.ptr == uid_s.begin()) {
      continue;
    }

    if (element_uid == uid) {
      return fextl::string(home_s);
    }
  }

  return {};
}

fextl::string GetHomeDirectory() {
  const char* HomeDir = getenv("HOME");

  // Try to get home directory from uid
  if (!HomeDir || !FHU::Filesystem::Exists(HomeDir)) {
    auto UIDHome = FindUserHomeThroughUID();
    if (!UIDHome.empty() && FHU::Filesystem::Exists(UIDHome)) {
      return UIDHome;
    }
  }

  // try the PWD
  if (!HomeDir || !FHU::Filesystem::Exists(HomeDir)) {
    HomeDir = getenv("PWD");
  }

  // Still doesn't exit? You get local
  if (!HomeDir || !FHU::Filesystem::Exists(HomeDir)) {
    HomeDir = ".";
  }

  return HomeDir;
}
#else
fextl::string GetHomeDirectory() {
  const char* HomeDir = getenv("WINEHOMEDIR");
  if (HomeDir) {
    // Skip over the \??\ prefix in the NT path since we want a DOS path
    HomeDir += 4;
  };

  if (!HomeDir) {
    HomeDir = getenv("LOCALAPPDATA");
  }

  if (!HomeDir) {
    HomeDir = ".";
  }

  return HomeDir;
}
#endif

fextl::string GetDataDirectory(bool Global, const PortableInformation& PortableInfo) {
  const char* DataOverride = getenv("FEX_APP_DATA_LOCATION");

  if (PortableInfo.IsPortable && (Global || !DataOverride)) {
    return fextl::fmt::format("{}/" POWERARM_DIR_NAME "/", PortableInfo.InterpreterPath);
  }

  if (Global) {
    return GLOBAL_DATA_DIRECTORY;
  }

  auto HomeDir = GetHomeDirectory();
  const char* DataXDG = getenv("XDG_DATA_HOME");
  const fextl::string LegacyDir = fextl::string {HomeDir} + "/." POWERARM_DIR_NAME "/";

  // If $HOME/.powerarm exists, use that
  if (FHU::Filesystem::Exists(LegacyDir)) {
    return LegacyDir;
  }

  fextl::string DataDir {};
  if (DataOverride) {
    // Data override will override the complete directory
    DataDir = DataOverride;
  } else {
    // use ~/.local/share if XDG_DATA_HOME is unset
    DataDir = DataXDG ? DataXDG : fmt::format("{}/.local/share", HomeDir);
    DataDir += "/" POWERARM_DIR_NAME "/";
  }

  return DataDir;
}

fextl::string GetConfigDirectory(bool Global, const PortableInformation& PortableInfo) {
  const char* ConfigOverride = getenv("FEX_APP_CONFIG_LOCATION");
  if (PortableInfo.IsPortable && Global) {
    return fextl::fmt::format("{}/" POWERARM_DIR_NAME "/", PortableInfo.InterpreterPath);
  } else if (ConfigOverride && !Global) {
    fextl::string AppConfigStr = ConfigOverride;
    if (FHU::Filesystem::IsRelative(AppConfigStr)) {
      AppConfigStr = PortableInfo.InterpreterPath + AppConfigStr;
    }

    return AppConfigStr;
  }

  fextl::string ConfigDir;
  if (Global) {
    return GLOBAL_DATA_DIRECTORY;
  }

  auto HomeDir = GetHomeDirectory();
  const char* ConfigXDG = getenv("XDG_CONFIG_HOME");

  const fextl::string LegacyDir = fextl::string {HomeDir} + "/." POWERARM_DIR_NAME "/";

  // If $HOME/.powerarm exists, use that
  if (FHU::Filesystem::Exists(LegacyDir)) {
    return LegacyDir;
  }

  if (ConfigOverride) {
    // Config override will override the complete directory
    ConfigDir = ConfigOverride;
  } else {
    // use ~/.config if XDG_CONFIG_HOME is unset
    ConfigDir = ConfigXDG ? ConfigXDG : fmt::format("{}/.config", HomeDir);
    ConfigDir += "/" POWERARM_DIR_NAME "/";
  }


  return ConfigDir;
}

fextl::string GetCacheDirectory() {
  const char* CacheOverride = getenv("FEX_APP_CACHE_LOCATION");
  if (CacheOverride) {
    // Callers append names (`cache/`, `codemap/`): without the separator a
    // location of /tmp/x would put the code cache in /tmp/xcache/.
    fextl::string Dir {CacheOverride};
    if (!Dir.empty() && Dir.back() != '/') {
      Dir += '/';
    }
    return Dir;
  }

#ifndef _WIN32
  auto HomeDir = GetHomeDirectory();
  const char* CacheXDG = getenv("XDG_CACHE_HOME");
  return (CacheXDG ? fextl::string {CacheXDG} : (fextl::string {HomeDir} + "/.cache")) + "/" POWERARM_DIR_NAME "/";
#else
  const char* PrefixAppData = getenv("LOCALAPPDATA");
  return PrefixAppData ? (fextl::string {PrefixAppData} + "\\" POWERARM_DIR_NAME "\\") : fextl::string {".\\"};
#endif
}

fextl::string GetConfigFileLocation(bool Global, const PortableInformation& PortableInfo) {
  return GetConfigDirectory(Global, PortableInfo) + "Config.json";
}

void InitializeConfigs(const PortableInformation& PortableInfo) {
  FEXCore::Config::SetDataDirectory(GetDataDirectory(false, PortableInfo), false);
  FEXCore::Config::SetDataDirectory(GetDataDirectory(true, PortableInfo), true);
  FEXCore::Config::SetConfigDirectory(GetConfigDirectory(false, PortableInfo), false);
  FEXCore::Config::SetConfigDirectory(GetConfigDirectory(true, PortableInfo), true);
  FEXCore::Config::SetConfigFileLocation(GetConfigFileLocation(false, PortableInfo), false);
  FEXCore::Config::SetConfigFileLocation(GetConfigFileLocation(true, PortableInfo), true);
}
} // namespace FEX::Config
