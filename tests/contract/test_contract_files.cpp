// Rack Registry - what store_files.hpp promises about names, processes and the
// guard of the writer lock.
//
// Copyright 2026 Summon Software Labs.
// Licensed under the Apache License, Version 2.0.

#if defined(_WIN32)
#include <windows.h>
#endif

#include <atomic>
#include <thread>

#include "store_cases.hpp"
#include "store_files.hpp"

using namespace storecase;

RR_TEST(foreign_names_of_every_script_do_not_disturb_a_listing) {
  Folder folder("listing");
  put(folder.path() / fs::path(u8"\u6771\u4eac.txt"), "a note");
  put(folder.path() / fs::path(u8"\u0416.rr"), "a note");
  put(folder.path() / "state.rr.tmp-1", "x");
  put(folder.path() / "state.rr.tmp-0", "x");
  put(folder.path() / "state.rr", "x");
  const auto found = internal::list_directory_matching(folder.path(), "state.rr.tmp-");
  RR_REQUIRE(found.size() == 2);
  RR_CHECK(found[0].filename() == "state.rr.tmp-0" && found[1].filename() == "state.rr.tmp-1");
  RR_CHECK(internal::list_directory_matching(folder.path() / "missing", "state").empty());
}

RR_TEST(a_file_error_can_name_a_path_of_every_script) {
  Folder folder("names");
  const fs::path missing = folder.path() / fs::path(u8"\u6771\u4eac.rr");
  RR_REQUIRE_CODE(internal::read_file(missing, 100), ErrorCode::IoFailure);
  fs::create_directory(missing);
  put(missing / "content", "x");
  RR_CHECK(!internal::remove_file(missing).has_value());
}

#if defined(_WIN32)
RR_TEST(a_process_that_may_not_be_asked_is_running) {
  // The system process: it always runs, and an ordinary account may not open it.
  RR_CHECK(internal::process_is_alive(4, std::nullopt));
  RR_CHECK(!internal::process_is_alive(0, std::nullopt));
  RR_CHECK(internal::process_is_alive(internal::current_process_id(),
                                      internal::process_start_marker(internal::current_process_id())));
  RR_CHECK(!internal::process_is_alive(internal::current_process_id(), std::uint64_t{1}));
  RR_CHECK(!internal::process_is_alive((std::uint64_t{1} << 32) + 4, std::nullopt));
}

RR_TEST(a_process_that_ended_with_259_is_gone) {
  STARTUPINFOW startup{};
  startup.cb = sizeof(startup);
  PROCESS_INFORMATION process{};
  wchar_t command[] = L"cmd.exe /d /c exit 259";
  RR_REQUIRE(CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr,
                            &startup, &process) != 0);
  WaitForSingleObject(process.hProcess, INFINITE);
  // The open handle keeps the identifier known, as another observer may.
  RR_CHECK(!internal::process_is_alive(process.dwProcessId, std::nullopt));
  CloseHandle(process.hThread);
  CloseHandle(process.hProcess);
}
#endif
