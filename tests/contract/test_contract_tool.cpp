// Rack Registry - contract of the inspection tool.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.
//
// Every case starts the real rackctl and looks at its exit code, its output and
// the files it leaves. The program is started here and not through the shared
// helper, because the arguments of these cases hold quotation marks and letters
// outside the system code page.

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#if defined(_WIN32)
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "../../tools/cli_support.hpp"
#include "test_framework.hpp"
#include "test_support.hpp"

// The downstream consumer is no part of this build; here its program runs as a
// function.
#define main rr_downstream_main
#include "../downstream/main.cpp"
#undef main

namespace {

using namespace rackregistry;  // NOLINT(google-build-using-namespace)

struct Answer {
  int code = -1;
  std::string out{};
  std::string err{};
};

std::filesystem::path utf8_path(const std::string& text) {
  return std::filesystem::path(
      std::u8string(reinterpret_cast<const char8_t*>(text.data()), text.size()));
}

std::string utf8_text(const std::filesystem::path& path) {
  const std::u8string text = path.u8string();
  return std::string(reinterpret_cast<const char*>(text.data()), text.size());
}

std::string bytes_of(const std::filesystem::path& path) {
  std::ifstream stream(path, std::ios::binary);
  std::ostringstream out;
  out << stream.rdbuf();
  return out.str();
}

void write_bytes(const std::filesystem::path& path, const std::string& bytes) {
  std::ofstream stream(path, std::ios::binary | std::ios::trunc);
  stream << bytes;
}

// Name and content of every file of a folder.
std::map<std::string, std::string> files_of(const std::filesystem::path& folder) {
  std::map<std::string, std::string> files;
  for (const auto& entry : std::filesystem::directory_iterator(folder)) {
    files[utf8_text(entry.path().filename())] = bytes_of(entry.path());
  }
  return files;
}

#if defined(_WIN32)

std::wstring quoted(const std::string& argument) {
  const std::wstring text = utf8_path(argument).wstring();
  std::wstring out = L"\"";
  std::size_t backslashes = 0;
  for (const wchar_t c : text) {
    if (c == L'\\') {
      ++backslashes;
      continue;
    }
    out.append(c == L'"' ? 2 * backslashes + 1 : backslashes, L'\\');
    backslashes = 0;
    out.push_back(c);
  }
  out.append(2 * backslashes, L'\\');
  out.push_back(L'"');
  return out;
}

#endif

// Runs a program. With `unwritable` its standard output is a file that was
// opened for reading only, so that every write to it fails.
Answer run_program(const std::filesystem::path& program, const std::vector<std::string>& arguments,
                   bool unwritable = false) {
  Answer answer;
  const rrtest::TempDir scratch("tool-output");
  const std::filesystem::path out_path = scratch.file("out.txt");
  const std::filesystem::path err_path = scratch.file("err.txt");
  write_bytes(out_path, "");
#if defined(_WIN32)
  std::wstring command = quoted(utf8_text(program));
  for (const std::string& argument : arguments) {
    command.push_back(L' ');
    command.append(quoted(argument));
  }
  command.push_back(L'\0');
  SECURITY_ATTRIBUTES inherit{};
  inherit.nLength = sizeof(inherit);
  inherit.bInheritHandle = TRUE;
  const HANDLE out =
      CreateFileW(out_path.c_str(), unwritable ? GENERIC_READ : GENERIC_WRITE,
                  FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, OPEN_EXISTING, 0, nullptr);
  const HANDLE err = CreateFileW(err_path.c_str(), GENERIC_WRITE,
                                 FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit, CREATE_ALWAYS, 0,
                                 nullptr);
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  startup.dwFlags = STARTF_USESTDHANDLES;
  startup.hStdOutput = out;
  startup.hStdError = err;
  PROCESS_INFORMATION process{};
  const BOOL created = CreateProcessW(nullptr, command.data(), nullptr, nullptr, TRUE,
                                      CREATE_NO_WINDOW, nullptr, nullptr, &startup, &process);
  CloseHandle(out);
  CloseHandle(err);
  if (created == 0) {
    return answer;
  }
  WaitForSingleObject(process.hProcess, INFINITE);
  DWORD code = 0;
  GetExitCodeProcess(process.hProcess, &code);
  answer.code = static_cast<int>(code);
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
#else
  const pid_t pid = ::fork();
  if (pid < 0) {
    return answer;
  }
  if (pid == 0) {
    (void)::dup2(::open(out_path.c_str(), unwritable ? O_RDONLY : O_WRONLY), STDOUT_FILENO);
    (void)::dup2(::open(err_path.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600), STDERR_FILENO);
    std::vector<std::string> texts;
    texts.push_back(program.string());
    texts.insert(texts.end(), arguments.begin(), arguments.end());
    std::vector<char*> argv;
    for (std::string& text : texts) {
      argv.push_back(text.data());
    }
    argv.push_back(nullptr);
    ::execv(argv[0], argv.data());
    ::_exit(127);
  }
  int status = 0;
  (void)::waitpid(pid, &status, 0);
  answer.code = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
#endif
  answer.out = bytes_of(out_path);
  answer.err = bytes_of(err_path);
  return answer;
}

// A folder of its own with one state file, and rackctl over that file.
class Store {
 public:
  explicit Store(const std::string& name = "state.rrstate")
      : folder_("tool"), state_(folder_.path() / utf8_path(name)) {}

  [[nodiscard]] const std::filesystem::path& state() const { return state_; }
  [[nodiscard]] const std::filesystem::path& folder() const { return folder_.path(); }
  [[nodiscard]] std::filesystem::path beside(const std::string& name) const {
    return folder_.path() / utf8_path(name);
  }

  [[nodiscard]] Answer run(std::vector<std::string> arguments, bool unwritable = false) const {
    arguments.push_back("--state");
    arguments.push_back(utf8_text(state_));
    return run_program(RR_TOOL_PATH, arguments, unwritable);
  }

  // Rack a with one member: generation 2, membership generation 1, sequence 2.
  [[nodiscard]] bool filled() const {
    return run({"register", "rack:a", "--units", "4", "--profile", "cp:x", "--provides",
                "power.ac.208v"})
                   .code == 0 &&
           run({"insert", "rack:a", "--member", "rm:1", "--asset", "asset:1", "--mount", "U1",
                "--expected-generation", "1", "--expected-membership-generation", "0"})
                   .code == 0;
  }

 private:
  rrtest::TempDir folder_;
  std::filesystem::path state_;
};

std::string joined(const std::vector<std::string>& arguments) {
  std::string text;
  for (const std::string& argument : arguments) {
    text.append(text.empty() ? "" : " ").append("'").append(argument).append("'");
  }
  return text;
}

bool holds(const std::string& text, std::string_view part) {
  return text.find(part) != std::string::npos;
}

// --- a JSON reader that only answers whether a text is one JSON value --------

class Json {
 public:
  static bool valid(std::string_view text) {
    while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) {
      text.remove_suffix(1);
    }
    if (!is_valid_utf8(text)) {
      return false;
    }
    Json json(text);
    return json.value() && json.at_ == text.size();
  }

 private:
  explicit Json(std::string_view text) : text_(text) {}

  bool take(char c) {
    if (at_ < text_.size() && text_[at_] == c) {
      ++at_;
      return true;
    }
    return false;
  }
  bool word(std::string_view expected) {
    if (text_.substr(at_, expected.size()) != expected) {
      return false;
    }
    at_ += expected.size();
    return true;
  }
  bool string() {
    if (!take('"')) {
      return false;
    }
    while (at_ < text_.size()) {
      const char c = text_[at_++];
      if (c == '"') {
        return true;
      }
      if (static_cast<unsigned char>(c) < 0x20) {
        return false;
      }
      if (c != '\\') {
        continue;
      }
      if (at_ >= text_.size()) {
        return false;
      }
      const char escape = text_[at_++];
      if (escape == 'u') {
        for (int i = 0; i < 4; ++i) {
          if (at_ >= text_.size() ||
              std::string_view("0123456789abcdefABCDEF").find(text_[at_]) ==
                  std::string_view::npos) {
            return false;
          }
          ++at_;
        }
      } else if (std::string_view("\"\\/bfnrt").find(escape) == std::string_view::npos) {
        return false;
      }
    }
    return false;
  }
  bool number() {
    const std::size_t start = at_;
    while (at_ < text_.size() && ascii_digit(text_[at_])) {
      ++at_;
    }
    return at_ > start && (text_[start] != '0' || at_ == start + 1);
  }
  bool list(char open, char close, bool named) {
    if (!take(open)) {
      return false;
    }
    if (take(close)) {
      return true;
    }
    do {
      if (named && !(string() && take(':'))) {
        return false;
      }
      if (!value()) {
        return false;
      }
    } while (take(','));
    return take(close);
  }
  bool value() {
    if (at_ >= text_.size()) {
      return false;
    }
    switch (text_[at_]) {
      case '{':
        return list('{', '}', true);
      case '[':
        return list('[', ']', false);
      case '"':
        return string();
      case 't':
        return word("true");
      case 'f':
        return word("false");
      default:
        return number();
    }
  }

  std::string_view text_;
  std::size_t at_ = 0;
};

#define CHECK_REFUSED(store, expected_exit, expected_text, ...)                             \
  do {                                                                                      \
    const std::vector<std::string> rr_arguments = __VA_ARGS__;                              \
    const Answer rr_answer = (store).run(rr_arguments);                                     \
    if (rr_answer.code != (expected_exit) || !holds(rr_answer.err, expected_text)) {        \
      ::rrtest::report_failure(__FILE__, __LINE__,                                          \
                               joined(rr_arguments) + "\n    exit code " +                  \
                                   std::to_string(rr_answer.code) + "\n    " +              \
                                   rr_answer.err + "\n    expected " +                      \
                                   std::to_string(expected_exit) + " with " + expected_text); \
    }                                                                                       \
  } while (false)

}  // namespace

// ---------------------------------------------------------------------------
// Command line
// ---------------------------------------------------------------------------

RR_TEST(help_is_a_success_in_every_form) {
  for (const char* form : {"--help", "-h", "help"}) {
    const Answer answer = run_program(RR_TOOL_PATH, {form});
    RR_CHECK_EQ(answer.code, 0);
    RR_CHECK(holds(answer.out, "Usage: rackctl"));
  }
  RR_CHECK_EQ(run_program(RR_TOOL_PATH, {}).code, 1);
}

RR_TEST(a_value_that_cannot_be_read_is_a_usage_error_and_touches_nothing) {
  const Store store;
  const std::vector<std::string> rack = {"register", "rack:a",    "--units",
                                         "4",        "--profile", "cp:x"};
  const std::vector<std::vector<std::string>> wrong = {
      {"--at", "12x"},          {"--at", ""},          {"--at", "-1"},
      {"--at", " 5"},           {"--at", "18446744073709551616"},
      {"--producer", "a b"},    {"--source", "nobody"}, {"--source-sequence", "1x"},
      {"--request-id", ""},     {"--request-id", "a b"}, {"--writer", "operator"},
      {"--actor", "a b"},       {"--provides", "UPPER"},
  };
  for (const std::vector<std::string>& pair : wrong) {
    std::vector<std::string> arguments = rack;
    arguments.insert(arguments.end(), pair.begin(), pair.end());
    CHECK_REFUSED(store, 1, "error: ", arguments);
  }
  CHECK_REFUSED(store, 1, "invalid_argument(", {"takeover", "--writer", "wr:x", "--at", "soon"});
  CHECK_REFUSED(store, 1, "invalid_argument(", {"list", "--at", "soon"});
  CHECK_REFUSED(store, 1, "malformed_identity(", {"verify", "--writer", "operator"});
  RR_CHECK(files_of(store.folder()).empty());
  RR_CHECK_EQ(run_program(RR_TOOL_PATH, {"list", "--state", ""}).code, 1);
}

RR_TEST(a_generation_of_zero_is_refused_and_ends_no_command_early) {
  const Store store;
  RR_REQUIRE(store.filled());
  const auto before = files_of(store.folder());
  CHECK_REFUSED(store, 1, "invalid_range(",
                {"remove", "rack:a", "--member", "rm:1", "--expected-generation", "0",
                 "--expected-membership-generation", "1"});
  CHECK_REFUSED(store, 1, "invalid_range(",
                {"move", "rack:a", "--member", "rm:1", "--mount", "U2", "--expected-generation",
                 "0", "--expected-membership-generation", "1"});
  CHECK_REFUSED(store, 1, "invalid_range(",
                {"replace", "rack:a", "--member", "rm:1", "--asset", "asset:2",
                 "--expected-generation", "0", "--expected-membership-generation", "1"});
  CHECK_REFUSED(store, 1, "invalid_range(",
                {"insert", "rack:a", "--member", "rm:2", "--asset", "asset:2", "--mount", "U2",
                 "--expected-generation", "0", "--expected-membership-generation", "1"});
  RR_CHECK(files_of(store.folder()) == before);
}

RR_TEST(an_option_is_neither_repeated_nor_dropped) {
  const Store store;
  RR_REQUIRE(store.filled());
  const auto before = files_of(store.folder());
  // Of two values one would be lost.
  CHECK_REFUSED(store, 1, "--power",
                {"register", "rack:b", "--units", "4", "--profile", "cp:x", "--power", "pdu-a",
                 "--power", "pdu-b"});
  // A requirement given under the name another command uses would be lost.
  CHECK_REFUSED(store, 1, "--provides",
                {"insert", "rack:a", "--member", "rm:2", "--asset", "asset:2", "--mount", "U2",
                 "--expected-generation", "2", "--expected-membership-generation", "1",
                 "--provides", "power.dc.48v"});
  CHECK_REFUSED(store, 1, "--mount",
                {"replace", "rack:a", "--member", "rm:1", "--asset", "asset:2", "--mount", "U3",
                 "--expected-generation", "2", "--expected-membership-generation", "1"});
  CHECK_REFUSED(store, 1, "--json", {"list", "--json=false"});
  CHECK_REFUSED(store, 1, "--to-generation", {"diff", "rack:a", "--to-generation", "2"});
  CHECK_REFUSED(store, 1, "--recursive", {"list", "--recursive"});
  CHECK_REFUSED(store, 1, "--unknown", {"list", "--unknown", "1"});
  // The second name would not have been looked at.
  CHECK_REFUSED(store, 1, "other.rrstate", {"verify", "other.rrstate"});
  CHECK_REFUSED(store, 1, "rack:b", {"show", "rack:a", "rack:b"});
  RR_CHECK(files_of(store.folder()) == before);
}

RR_TEST(what_the_help_requires_is_not_guessed) {
  const Store store;
  RR_REQUIRE(store.filled());
  const auto before = files_of(store.folder());
  CHECK_REFUSED(store, 1, "--mount is required",
                {"insert", "rack:a", "--member", "rm:2", "--asset", "asset:2",
                 "--expected-generation", "2", "--expected-membership-generation", "1"});
  CHECK_REFUSED(store, 1, "--profile is required", {"register", "rack:b", "--units", "4"});
  CHECK_REFUSED(store, 1, "--profile is required",
                {"set-structure", "rack:a", "--units", "6", "--expected-generation", "2"});
  RR_CHECK(files_of(store.folder()) == before);
}

RR_TEST(every_number_is_read_as_a_whole) {
  const Store store;
  for (const char* number : {"+4", "-4", " 4", "4 ", "4x", "0x4", "4.0", "", "18446744073709551616",
                             "99999999999999999999", "340282366920938463463374607431768211456"}) {
    CHECK_REFUSED(store, 1, "invalid_argument(",
                  {"register", "rack:a", "--units", number, "--profile", "cp:x"});
  }
  RR_CHECK(files_of(store.folder()).empty());
}

RR_TEST(a_wrong_expected_state_is_refused_before_authority_is_taken) {
  const Store store;
  RR_REQUIRE(store.filled());
  const auto before = files_of(store.folder());
  CHECK_REFUSED(store, 1, "invalid_enum_value(",
                {"lifecycle", "rack:a", "--to", "commissioned", "--expected-generation", "2",
                 "--expected-state", "sleeping"});
  // The epoch in the lock record tells that nobody became the writer.
  RR_CHECK(files_of(store.folder()) == before);
}

RR_TEST(a_rejection_is_printed_with_its_code_and_its_whole_context) {
  const Store store;
  auto holder = RackStore::open(rrtest::store_options_for(store.state(), "wr:holder"));
  RR_REQUIRE_OK(holder);
  const Answer answer = store.run({"register", "rack:a", "--units", "4", "--profile", "cp:x"});
  RR_CHECK_EQ(answer.code, 2);
  RR_CHECK(holds(answer.err, "writer_lock_held(900): "));
  RR_CHECK(holds(answer.err, "operation=open"));
  RR_CHECK(holds(answer.err, "related=wr:holder"));
  RR_REQUIRE_OK(holder.value()->close());
  CHECK_REFUSED(store, 1, "invalid_argument(100): ", {"nonsense"});
}

RR_TEST(a_request_that_is_refused_ends_with_two) {
  const Store store;
  RR_REQUIRE(store.filled());
  const std::string before = bytes_of(store.state());
  CHECK_REFUSED(store, 2, "unknown_rack_id(", {"show", "rack:none"});
  CHECK_REFUSED(store, 2, "unknown_rack_id(", {"members", "rack:none"});
  CHECK_REFUSED(store, 2, "unknown_rack_id(", {"occupancy", "rack:none"});
  CHECK_REFUSED(store, 2, "unknown_rack_id(", {"free", "rack:none"});
  CHECK_REFUSED(store, 2, "unknown_rack_id(", {"shared", "rack:none"});
  CHECK_REFUSED(store, 2, "duplicate_rack_id(",
                {"register", "rack:a", "--units", "4", "--profile", "cp:x"});
  CHECK_REFUSED(store, 2, "stale_rack_generation(",
                {"remove", "rack:a", "--member", "rm:1", "--expected-generation", "9",
                 "--expected-membership-generation", "1"});
  CHECK_REFUSED(store, 2, "occupancy_overlap(",
                {"insert", "rack:a", "--member", "rm:2", "--asset", "asset:2", "--mount", "U1",
                 "--expected-generation", "2", "--expected-membership-generation", "1"});
  CHECK_REFUSED(store, 2, "compatibility_unsatisfied(",
                {"insert", "rack:a", "--member", "rm:2", "--asset", "asset:2", "--mount", "U2",
                 "--expected-generation", "2", "--expected-membership-generation", "1",
                 "--requires", "power.dc.48v"});
  RR_CHECK(bytes_of(store.state()) == before);
}

// ---------------------------------------------------------------------------
// Output
// ---------------------------------------------------------------------------

RR_TEST(an_answer_that_cannot_be_written_is_no_success) {
  const Store store;
  RR_REQUIRE(store.filled());
  for (const std::vector<std::string>& arguments :
       std::vector<std::vector<std::string>>{{"version"},
                                             {"list"},
                                             {"list", "--json"},
                                             {"show", "rack:a"},
                                             {"verify"},
                                             {"lock-status", "--json"}}) {
    const Answer answer = store.run(arguments, true);
    RR_CHECK_EQ(answer.code, 2);
    RR_CHECK(holds(answer.err, "io_failure(700): "));
  }
}

RR_TEST(json_escapes_are_complete) {
  RR_CHECK_EQ(cli::json_escape(std::string_view("a\x01z\x1f", 4)), std::string("a\\u0001z\\u001f"));
  // A byte that is no UTF-8 cannot stand in JSON as it is.
  RR_CHECK(Json::valid(cli::json_string("caf\xE9")));
  RR_CHECK_EQ(cli::json_string("caf\xC3\xA9"), std::string("\"caf\xC3\xA9\""));
}

RR_TEST(letters_outside_the_code_page_arrive_and_leave_unchanged) {
  const Store store;
  // Quotation marks, a backslash at the end, German, Polish and Japanese.
  const std::string label = "say \"hi\" * Gr\xC3\xB6\xC3\x9F" "e \xC5\x81\xC3\xB3" "d\xC5\xBA "
                            "\xE6\x97\xA5\xE6\x9C\xAC \\";
  const Answer registered = store.run(
      {"register", "rack:a", "--units", "4", "--profile", "cp:x", "--label", label, "--note", label});
  RR_CHECK_EQ(registered.code, 0);
  const auto reader = RackStore::open([&] {
    StoreOptions options;
    options.path = store.state();
    options.read_only = true;
    return options;
  }());
  RR_REQUIRE_OK(reader);
  const auto view = reader.value()->rack(RackId::parse("rack:a").value());
  RR_REQUIRE_OK(view);
  RR_CHECK_EQ(view.value().label().text(), label);

  const Answer json = store.run({"show", "rack:a", "--json"});
  RR_CHECK_EQ(json.code, 0);
  RR_CHECK(Json::valid(json.out));
  RR_CHECK(holds(json.out, "\\\"hi\\\" * Gr\xC3\xB6\xC3\x9F" "e"));
  RR_CHECK(holds(json.out, "\xE6\x97\xA5\xE6\x9C\xAC \\\\"));
  RR_CHECK(holds(store.run({"show", "rack:a"}).out, label));
}

RR_TEST(a_state_file_may_be_named_with_any_letter) {
  const Store store("\xE6\x97\xA5\xE6\x9C\xAC-\xC5\x82.rrstate");
  RR_REQUIRE(store.filled());
  RR_CHECK(std::filesystem::exists(store.state()));
  RR_CHECK_EQ(files_of(store.folder()).size(), std::size_t{3});
  const Answer listed = store.run({"list"});
  RR_CHECK_EQ(listed.code, 0);
  RR_CHECK(holds(listed.out, "rack:a units=4"));
  RR_CHECK_EQ(store.run({"verify"}).code, 0);
  const Answer exported =
      store.run({"export", "--out", utf8_text(store.beside("\xE6\x97\xA5.image"))});
  RR_CHECK_EQ(exported.code, 0);
  RR_CHECK(std::filesystem::exists(store.beside("\xE6\x97\xA5.image")));
}

RR_TEST(every_json_answer_is_valid_in_every_state_of_the_lock) {
  const Store store;
  const auto lock_state = [&]() {
    const Answer answer = store.run({"lock-status", "--json"});
    RR_CHECK_EQ(answer.code, 0);
    RR_CHECK(Json::valid(answer.out));
    return answer.out;
  };
  RR_CHECK(holds(lock_state(), "\"state\":\"unlocked\""));
  RR_REQUIRE(store.filled());
  // Released: free, and the last epoch stays visible.
  RR_CHECK(holds(lock_state(), "\"state\":\"unlocked\""));
  RR_CHECK(holds(lock_state(), "\"writer\":\"wr:rackctl\""));
  for (const std::vector<std::string>& arguments : std::vector<std::vector<std::string>>{
           {"list", "--json"},
           {"show", "rack:a", "--json"},
           {"members", "rack:a", "--json"},
           {"occupancy", "rack:a", "--json"},
           {"verify", "--json"},
           {"insert", "rack:a", "--member", "rm:2", "--asset", "asset:2", "--mount", "zero-u",
            "--expected-generation", "2", "--expected-membership-generation", "1", "--json"}}) {
    const Answer answer = store.run(arguments);
    RR_CHECK_EQ(answer.code, 0);
    RR_CHECK(Json::valid(answer.out));
  }
  {
    auto holder = RackStore::open(rrtest::store_options_for(store.state(), "wr:holder"));
    RR_REQUIRE_OK(holder);
    RR_CHECK(holds(lock_state(), "\"state\":\"held_by_another_process\""));
    // An operator takes the authority of the live writer away.
    const Answer taken = store.run({"takeover", "--writer", "wr:operator"});
    RR_CHECK_EQ(taken.code, 0);
    RR_CHECK(holds(lock_state(), "\"taken_over_from\":\"wr:holder\""));
    RegisterRackRequest late;
    late.structure.id = RackId::parse("rack:late").value();
    late.structure.unit_count = 4;
    late.structure.profile.id = CompatibilityProfileId::parse("cp:x").value();
    late.identity.provenance = rrtest::provenance_for("late", 1);
    RR_REQUIRE_CODE(holder.value()->register_rack(late), ErrorCode::StaleWriterFenced);
    RR_REQUIRE_OK(holder.value()->close());
  }
  write_bytes(store.beside("state.rrstate.lock"), "no lock record \"\\\x01\n");
  RR_CHECK(holds(lock_state(), "\"state\":\"invalid\""));
}

// ---------------------------------------------------------------------------
// Reading
// ---------------------------------------------------------------------------

RR_TEST(reading_creates_and_changes_nothing) {
  const std::vector<std::vector<std::string>> commands = {
      {"list"},           {"show", "rack:a"}, {"members", "rack:a"}, {"occupancy", "rack:a"},
      {"free", "rack:a"}, {"shared", "rack:a"}, {"diff", "rack:a"},  {"verify"},
      {"recover"},        {"rejections"},     {"export"}};
  const Store none;
  for (const std::vector<std::string>& arguments : commands) {
    RR_CHECK_EQ(none.run(arguments).code, 2);
  }
  RR_CHECK_EQ(none.run({"lock-status"}).code, 0);
  RR_CHECK_EQ(none.run({"list", "--allow-missing"}).code, 0);
  RR_CHECK(files_of(none.folder()).empty());

  // Beside a live writer.
  const Store store;
  RR_REQUIRE(store.filled());
  auto holder = RackStore::open(rrtest::store_options_for(store.state(), "wr:holder"));
  RR_REQUIRE_OK(holder);
  const auto before = files_of(store.folder());
  for (const std::vector<std::string>& arguments : commands) {
    RR_CHECK_EQ(store.run(arguments).code, 0);
  }
  RR_CHECK(files_of(store.folder()) == before);
  RR_REQUIRE_OK(holder.value()->close());
}

RR_TEST(a_damaged_state_ends_with_two_whatever_the_damage) {
  const Store store;
  // Without a producer the header has its fixed length of 125 bytes.
  RR_REQUIRE(store.run({"register", "rack:a", "--units", "4", "--profile", "cp:x", "--producer", ""})
                 .code == 0);
  RR_REQUIRE(store.run({"insert", "rack:a", "--member", "rm:1", "--asset", "asset:1", "--mount",
                        "U1", "--expected-generation", "1", "--expected-membership-generation",
                        "0", "--producer", ""})
                 .code == 0);
  std::filesystem::remove(store.beside("state.rrstate.prev"));
  const std::string whole = bytes_of(store.state());
  constexpr std::size_t kHeader = 125;
  RR_REQUIRE(whole.size() > kHeader + 8);

  // Damage under intact digests: a value outside its enumeration, which the
  // reader answers with the code a wrong argument has as well.
  std::string sealed;
  for (std::size_t at = kHeader; at < whole.size() - 8 && sealed.empty(); ++at) {
    std::vector<std::uint8_t> image(whole.begin(), whole.end());
    image[at] = 0xEE;
    const auto payload = sha256(image.data() + kHeader, image.size() - kHeader - 8);
    std::copy(payload.begin(), payload.end(), image.begin() + 60);
    const auto header = sha256(image.data(), kHeader - 32);
    std::copy(header.begin(), header.end(), image.begin() + kHeader - 32);
    const auto read = RackSnapshot::from_bytes(image.data(), image.size());
    if (!read && category_of(read.error().code) == ErrorCategory::Input) {
      sealed.assign(image.begin(), image.end());
    }
  }
  RR_CHECK(!sealed.empty());
  std::string flipped = whole;
  flipped[flipped.size() / 2] = static_cast<char>(flipped[flipped.size() / 2] ^ 0x10);
  for (const std::string& damaged :
       {std::string(), whole.substr(0, 40), whole.substr(0, whole.size() - 1), whole + "x", flipped,
        std::string("nothing of this kind"), sealed}) {
    write_bytes(store.state(), damaged);
    for (const char* command : {"verify", "recover"}) {
      RR_CHECK_EQ(store.run({command}).code, 2);
    }
    RR_CHECK_EQ(store.run({"show", "rack:a"}).code, 2);
    RR_CHECK_EQ(
        store.run({"register", "rack:b", "--units", "4", "--profile", "cp:x"}).code, 2);
    RR_CHECK(bytes_of(store.state()) == damaged);
  }

  // With a retained generation the store opens again and says so.
  write_bytes(store.state(), whole);
  RR_REQUIRE(store.run({"register", "rack:b", "--units", "4", "--profile", "cp:x"}).code == 0);
  write_bytes(store.state(), "damage");
  RR_CHECK_EQ(store.run({"verify"}).code, 2);
  const Answer recovered = store.run({"recover"});
  RR_CHECK_EQ(recovered.code, 0);
  RR_CHECK(holds(recovered.out, "loaded_previous"));
  RR_CHECK(holds(recovered.out, "current_rejected="));
}

RR_TEST(a_diff_answers_for_the_rack_and_the_generations_it_was_asked_for) {
  const Store store;
  RR_REQUIRE(store.filled());
  RR_CHECK_EQ(store.run({"diff", "rack:a"}).code, 0);
  CHECK_REFUSED(store, 2, "unknown_rack_id(", {"diff", "rack:none"});
  const Answer retained = store.run({"diff", "rack:a", "--from", "1"});
  RR_CHECK_EQ(retained.code, 0);
  RR_CHECK(holds(retained.out, "generation 1 -> 2"));
  RR_CHECK(holds(retained.out, "retained previous publication"));
  RR_CHECK_EQ(store.run({"diff", "rack:a", "--from", "1", "--to-generation", "2"}).code, 0);
  // Generation 9 does not exist: the comparison 1 -> 2 is no answer to it.
  CHECK_REFUSED(store, 2, "generation_not_retained(",
                {"diff", "rack:a", "--from", "1", "--to-generation", "9"});
  CHECK_REFUSED(store, 2, "generation_not_retained(", {"diff", "rack:a", "--from", "9"});
  CHECK_REFUSED(store, 1, "invalid_range(", {"diff", "rack:a", "--from", "0"});
  CHECK_REFUSED(store, 1, "invalid_argument(", {"diff", "rack:a", "--from", "1x"});
}

RR_TEST(a_retried_command_publishes_nothing_again) {
  const Store store;
  RR_REQUIRE(store.filled());
  const std::vector<std::string> insert = {"insert", "rack:a", "--member", "rm:2", "--asset",
                                           "asset:2", "--mount", "U2", "--expected-generation", "2",
                                           "--expected-membership-generation", "1", "--request-id",
                                           "job-1", "--json"};
  const Answer first = store.run(insert);
  RR_CHECK_EQ(first.code, 0);
  RR_CHECK(holds(first.out, "\"replayed\":false"));
  const std::string published = bytes_of(store.state());
  const std::string previous = bytes_of(store.beside("state.rrstate.prev"));
  const Answer second = store.run(insert);
  RR_CHECK_EQ(second.code, 0);
  RR_CHECK(holds(second.out, "\"replayed\":true"));
  RR_CHECK(holds(second.out, "\"generation\":3"));
  RR_CHECK(bytes_of(store.state()) == published);
  RR_CHECK(bytes_of(store.beside("state.rrstate.prev")) == previous);
  // The same name for another request.
  CHECK_REFUSED(store, 2, "request_id_conflict(",
                {"insert", "rack:a", "--member", "rm:3", "--asset", "asset:3", "--mount", "U3",
                 "--expected-generation", "3", "--expected-membership-generation", "2",
                 "--request-id", "job-1"});
}

// ---------------------------------------------------------------------------
// Export
// ---------------------------------------------------------------------------

RR_TEST(an_export_never_writes_over_the_store) {
  const Store store;
  RR_REQUIRE(store.filled());
  std::filesystem::remove(store.beside("state.rrstate.prev"));
  const auto before = files_of(store.folder());
  for (const char* name : {"state.rrstate", "state.rrstate.prev", "state.rrstate.lock"}) {
    CHECK_REFUSED(store, 1, "--out", {"export", "--out", utf8_text(store.beside(name))});
    CHECK_REFUSED(store, 1, "--out",
                  {"export", "--out", utf8_text(store.folder() / "." / "x" / ".." / name)});
  }
  RR_CHECK(files_of(store.folder()) == before);
  CHECK_REFUSED(store, 1, "--out", {"export", "--out", ""});
}

RR_TEST(an_export_is_the_published_state_byte_for_byte) {
  const Store store;
  {
    auto writer = RackStore::open(rrtest::store_options_for(store.state(), "wr:other-program"));
    RR_REQUIRE_OK(writer);
    RegisterRackRequest request;
    request.structure.id = RackId::parse("rack:a").value();
    request.structure.unit_count = 4;
    request.structure.profile.id = CompatibilityProfileId::parse("cp:x").value();
    request.identity.provenance = rrtest::provenance_for("other-program", 1);
    RR_REQUIRE_OK(writer.value()->register_rack(request));
    RR_REQUIRE_OK(writer.value()->close());
  }
  const std::filesystem::path out = store.beside("image.rrstate");
  write_bytes(out, std::string(100000, 'x'));  // longer than the image
  const Answer exported = store.run({"export", "--out", utf8_text(out)});
  RR_CHECK_EQ(exported.code, 0);
  RR_CHECK(bytes_of(out) == bytes_of(store.state()));
  const auto info = RackStore::inspect(store.state());
  RR_REQUIRE_OK(info);
  RR_CHECK(holds(exported.out, "state_digest " + info.value().payload_digest.to_hex()));
}

RR_TEST(an_export_that_fails_says_so_and_leaves_nothing) {
  const Store store;
  RR_REQUIRE(store.filled());
  std::filesystem::create_directory(store.beside("folder"));
  const auto names = [&] {
    std::vector<std::string> list;
    for (const auto& entry : std::filesystem::directory_iterator(store.folder())) {
      list.push_back(utf8_text(entry.path().filename()));
    }
    std::sort(list.begin(), list.end());
    return list;
  };
  const std::vector<std::string> before = names();
  CHECK_REFUSED(store, 2, "io_failure(",
                {"export", "--out", utf8_text(store.beside("folder"))});
  CHECK_REFUSED(store, 2, "io_failure(",
                {"export", "--out", utf8_text(store.beside("missing") / "image")});
  RR_CHECK(names() == before);
#if !defined(_WIN32)
  if (std::filesystem::exists("/dev/full")) {
    CHECK_REFUSED(store, 2, "io_failure(", {"export", "--out", "/dev/full"});
  }
#endif
}

// ---------------------------------------------------------------------------
// The programs beside the tool. They are options of the build, so a program
// that was not built is left out.
// ---------------------------------------------------------------------------

RR_TEST(the_benchmark_removes_only_its_own_files_and_refuses_bad_numbers) {
  const std::filesystem::path program = rrtest::helper_executable("bench_rack_registry");
  if (!std::filesystem::exists(program)) {
    return;
  }
  const rrtest::TempDir scratch("bench");
  write_bytes(scratch.file("benchmark.rrstate"), "mine");
  write_bytes(scratch.file("notes.txt"), "mine as well");
  const auto before = files_of(scratch.path());
  const std::string folder = utf8_text(scratch.path());
  RR_CHECK_EQ(
      run_program(program, {"--racks", "2", "--members", "2", "--scratch", folder}).code, 0);
  RR_REQUIRE(std::filesystem::exists(scratch.path()));
  RR_CHECK(files_of(scratch.path()) == before);
  for (const std::vector<std::string>& wrong :
       std::vector<std::vector<std::string>>{{"--racks", "2x"},
                                             {"--racks", "-1"},
                                             {"--racks", "0"},
                                             {"--racks"},
                                             {"--members", "abc"},
                                             {"--members", "600"},
                                             {"--scratch"},
                                             {"--rack", "2"}}) {
    std::vector<std::string> arguments = {"--scratch", folder};
    arguments.insert(arguments.end(), wrong.begin(), wrong.end());
    RR_CHECK_EQ(run_program(program, arguments).code, 1);
  }
}

RR_TEST(the_examples_succeed_twice_in_a_row) {
  const rrtest::TempDir scratch("examples");
  const std::string state = utf8_text(scratch.file("example.rrstate"));
  for (const char* name :
       {"example_durable_store", "example_rack_lifecycle", "example_occupancy_query"}) {
    const std::filesystem::path program = rrtest::helper_executable(name);
    if (!std::filesystem::exists(program)) {
      continue;
    }
    for (int time = 0; time < 2; ++time) {
      RR_CHECK_EQ(run_program(program, {state}).code, 0);
    }
  }
}

RR_TEST(the_downstream_consumer_runs_twice_and_keeps_a_file_that_is_not_its_own) {
  const rrtest::TempDir scratch("downstream");
  const auto consumer = [](std::string path) {
    std::string name = "downstream_consumer";
    char* arguments[] = {name.data(), path.data(), nullptr};
    return rr_downstream_main(path.empty() ? 1 : 2, arguments);
  };
  const std::string fresh = scratch.file("fresh.rrstate").string();
  RR_CHECK_EQ(consumer(fresh), 0);
  RR_CHECK_EQ(consumer(fresh), 0);
  RR_CHECK_EQ(consumer(""), 0);
  RR_CHECK(files_of(scratch.path()).empty());
  write_bytes(scratch.file("other.rrstate"), "mine");
  RR_CHECK_NE(consumer(scratch.file("other.rrstate").string()), 0);
  RR_CHECK_EQ(bytes_of(scratch.file("other.rrstate")), std::string("mine"));
}
