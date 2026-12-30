# MCP server
*Help → About & settings → MCP server* starts a [Model Context Protocol](https://modelcontextprotocol.io) server on `http://127.0.0.1:<port>/mcp` (Streamable HTTP, JSON responses). It only listens on localhost and refuses requests whose `Origin` isn't localhost. Tool calls run one at a time in the background, so the window keeps responding while an agent works, and the title bar shows which tool is running. Closing the project, changing the process, starting a dump and editing structs have to wait until that tool is done. A call that takes longer than 10 minutes is answered with an error.

| Tool | Does |
|---|---|
| `get_process` | Name, PID and main module of the attached process |
| `get_provider_status` | Active memory provider, connection state and supported capabilities |
| `get_session_status` | Attached process, provider, project, config and dump state in one place |
| `connect_injected_dll` | Finds a game with an injected UEMenu DLL, attaches to it and imports its engine offsets without asking for a PID |
| `start_dump` | Starts a dump in the background, creating a project folder from the argument or executable name when needed |
| `cancel_dump` | Asks the running dump to stop at the next safe point |
| `list_modules` | Loaded modules, optionally filtered by name |
| `list_regions` | Committed memory regions, filtered by protection, readable/writable/executable flags or minimum size |
| `read_memory` | Reads up to 4096 bytes as a hex dump, byte array, typed integer/float values, UTF-8 string or UTF-16 string |
| `write_memory` | Writes up to 4096 bytes from hex or a typed value, with `dry_run` and read-back verification |
| `run_lua` | Runs Lua with the [Lua API](Lua.md) and returns its output |
| `export_lua` | Exports a Lua script to C++ for the MDK and the internal SDK, or returns the C++ with `write` false |
| `get_log` | The newest log entries |
| `get_dump_status` | Whether a dump is running, paused or finished. For a paused one: the problem, every check with raw values, the likely causes and the decryption script |
| `test_fix` | Tries a decryption script, engine config changes, member offsets or global addresses for a paused dump on the running game, without changing anything |
| `apply_fix` | Saves such a fix and continues the dump |
| `continue_dump` | Continues a paused dump with the current config (an edited file is only read by `apply_fix` with `reload_config`), or with `ignore_problem` despite the failed check |
| `find_strings` | Finds text in the main module and the code that uses it. Works without a dump |
| `disassemble` | The assembly of a function, or of a number of instructions, with known names and strings |
| `find_references` | The code and data that use an address |
| `find_types` | Searches dumped classes, structs, enums and functions by name or path |
| `get_type` | One class or struct (supers, size, members with offsets, functions) or enum (values) |
| `find_objects` | Searches the game's live objects by name, class (optionally with subclasses) or exact path |
| `inspect_object` | Current values of an object's or struct's reflected members, nested structs expanded to a depth |
| `write_object_member` | Writes a reflected object/struct member, including dotted nested struct paths, a typed value or exact hex bytes, with optional dry run and verification |
| `list_project_files` | Lists files and folders inside the current project folder, with path, extension, recursion and pagination filters |
| `read_project_file` | Reads a project file in chunks as UTF-8 or hex, returning size, offset and next offset |
| `get_config` | The engine config as TOML, the resolved offsets, every member offset in effect and the loaded decryption hooks |
| `scan_pattern` | Finds a byte pattern in the main module's code, optionally following the RIP-relative operand |
| `generate` | Writes the SDK, internal SDK, MDK, Dumpspace files, IDA mappings, FName dump, or the GObjects and vtable dumps (with the game attached), into the project folder. `language` picks C++, [Rust, C# or Lua](Languages.md) for the SDK and MDK |
| `list_dumpspace_configs` | The engine configs on Dumpspace, optionally filtered by game name. Needs *Config downloads* turned on in the settings |
| `download_dumpspace_config` | Saves a game's Dumpspace config into `Configs` (named after the attached game or `executable`) and loads it for the attached game, or returns the files with `preview`. Needs *Config downloads* turned on in the settings |
| `find_offsets` | Searches the attached game for GNames, GObjects, GWorld, WorldSignificanceManagers, ProcessEvent and DrawTransition and compares them with the config; `save` writes them into it and reloads it |
| `check_decryption` | Translates the decryption script to C++ like the exports do and reports its hooks or the failing line |

`read_memory` formats: `hex`, `bytes`, `u8`, `u16`, `u32`, `u64`, `i8`, `i16`, `i32`, `i64`, `f32`, `f64`, `string` and `utf16`. Numeric formats require the requested size to be a multiple of the value width. `write_memory` and `write_object_member` work through the active provider, use the write capability reported by `get_provider_status`, and return before/expected/after bytes. Project file paths are resolved below the project folder and cannot escape it with `..`, absolute paths or symlinks.

To connect a client, add the address as an HTTP MCP server, for example `claude mcp add --transport http uedumper http://127.0.0.1:8765/mcp`.

See [Repairing a dump](Repair.md) for how the repair tools work together.
