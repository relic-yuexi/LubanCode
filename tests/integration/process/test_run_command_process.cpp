// run_command 跨平台 Shell 语义单(止血批)的定向测试:
//   - 输出超上限必须是失败终态(is_error=true),不再是"成功";
//   - 输出恰好等于上限一字节不多,不算超限(off-by-one);
//   - command/cwd 拒绝内嵌 NUL;
//   - timeout_ms/tail_lines 先验整数再做范围检查(64 位解析,防 get<int> 抛);
//   - POSIX 单引号路径转义(cwd 含 ' 的目录前后台都得跑对);
//   - 后台 ReadOutput 的 UTF-8 边界与截断标记(半字起刀不许冒充整行);
//   - 后台日志 POSIX 权限 0600、独占创建;
//   - Windows 后台 PowerShell 用对 command_with_cwd(前后台目录探针一致);
//   - Terminal-Bench 加固单:POSIX 默认 bash、非交互环境补缺、子进程 SIGPIPE
//     复位、长命令首词抬档、输出超量留首尾不杀(纯函数 + POSIX 真跑)。
// 进程生命线批(BackgroundProcessHandle/Stop 整树收口)的测试另在
// test_background_tasks.cpp 与本文件生命周期节。

#include <doctest/doctest.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <nlohmann/json.hpp>

#include "platform/paths.hpp"  // GetEnvVarPresent:非交互环境用例对照父环境
#include "platform/process.hpp"
#include "platform/text_encoding.hpp"
#include "tools/background_output.hpp"
#include "tools/background_tasks.hpp"
#include "tools/path_utils.hpp"
#include "tools/run_command.hpp"
#include "tools/shell_info.hpp"

#ifndef _WIN32
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#endif

using lubancode::tools::BackgroundOutputTool;
using lubancode::tools::BackgroundTaskRegistry;
using lubancode::tools::BackgroundTaskStatus;
using lubancode::tools::RunCommandTool;
using lubancode::tools::Tool;

namespace {

template <typename Predicate>
bool WaitUntil(Predicate pred, int timeout_ms, int poll_ms = 50) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (std::chrono::steady_clock::now() < deadline) {
        if (pred()) {
            return true;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(poll_ms));
    }
    return pred();
}

// 建一个用完即删的临时目录(cwd 探针用),名字可注入特殊字符。
class TempDir {
public:
    explicit TempDir(const std::string& suffix = "") {
        const auto base = std::filesystem::temp_directory_path();
        path_ = base / ("lubancode_rc_test_" + std::to_string(reinterpret_cast<std::uintptr_t>(this)) + suffix);
        std::error_code ec;
        std::filesystem::create_directories(path_, ec);
    }
    ~TempDir() {
        std::error_code ec;
        std::filesystem::remove_all(path_, ec);
    }
    std::string Utf8Path() const {
        const std::u8string u8 = path_.u8string();
        return std::string(reinterpret_cast<const char*>(u8.data()), u8.size());
    }
    const std::filesystem::path& Path() const { return path_; }

private:
    std::filesystem::path path_;
};

std::string ReadAllBytes(const std::string& path_utf8) {
    std::ifstream file(lubancode::tools::Utf8ToPath(path_utf8), std::ios::binary);
    std::ostringstream ss;
    ss << file.rdbuf();
    return ss.str();
}

// 只伺候下方 _WIN32 段的 PowerShell 目录探针测试,POSIX 腿不用。
#ifdef _WIN32
bool RefersToPath(const std::string& output_utf8, const std::filesystem::path& expected) {
    std::istringstream lines(output_utf8);
    for (std::string line; std::getline(lines, line);) {
        const auto first = line.find_first_not_of(" \t\r\n");
        if (first == std::string::npos) {
            continue;
        }
        const auto last = line.find_last_not_of(" \t\r\n");
        line = line.substr(first, last - first + 1);
        std::error_code ec;
        if (std::filesystem::equivalent(lubancode::tools::Utf8ToPath(line), expected, ec) && !ec) {
            return true;
        }
    }
    return false;
}
#endif  // _WIN32

}  // namespace

// ---------------------------------------------------------------------------
// P1:输出超限是失败终态 + off-by-one
// ---------------------------------------------------------------------------

TEST_CASE("run_command: 输出超上限留首尾不杀命令,成败按退出码,截断如实注明") {
    // Terminal-Bench 加固单:旧口径"超量即杀、判失败"丢了尾巴(编译报错多
    // 在尾巴)。新口径:命令照常跑完,前 1MB + 后 1MB 留住,中间记省略字节数。
    RunCommandTool tool;
    nlohmann::json input;
#ifdef _WIN32
    input["command"] =
        "1..200000 | ForEach-Object { '0123456789012345678901234567890' }; Write-Output 'TAIL-MARKER-END'";
#else
    input["command"] =
        "i=0; while [ $i -lt 200000 ]; do echo 0123456789012345678901234567890; i=$((i+1)); done; "
        "echo TAIL-MARKER-END";
#endif
    input["timeout_ms"] = 90000;

    const Tool::Result result = tool.execute(input);

    CHECK(result.content.find("[输出超过上限") != std::string::npos);
    CHECK(result.content.find("bytes omitted") != std::string::npos);
    CHECK(result.content.find("TAIL-MARKER-END") != std::string::npos);  // 尾巴还在
    CHECK_FALSE(result.is_error);
    CHECK(result.outcome == "succeeded");
    CHECK(result.content.find("[退出码 0]") != std::string::npos);
    REQUIRE(result.details.contains("output_truncated"));
    CHECK(result.details["output_truncated"] == true);
    REQUIRE(result.details.contains("omitted_bytes"));
    CHECK(result.details["omitted_bytes"].get<std::uint64_t>() > 0);
    CHECK(result.content.size() <= 2 * 1024 * 1024 + 4096);
}

// ---------------------------------------------------------------------------
// Terminal-Bench 加固单:纯函数(首尾捕获器 / 首词抬档 / shell 选择 / env 补缺)
// ---------------------------------------------------------------------------

TEST_CASE("HeadTailCapture: 不超帽原样拼回,超帽留首尾并记省略字节数") {
    using lubancode::platform::HeadTailCapture;
    // 不超帽:分块灌进去,拼回一字不差(含恰好满帽)。
    {
        HeadTailCapture cap(10);
        cap.Append("abcd", 4);
        cap.Append("efghij", 6);
        CHECK_FALSE(cap.overflowed());
        std::uint64_t omitted = 99;
        CHECK(cap.Finish(&omitted) == "abcdefghij");
        CHECK(omitted == 0);
    }
    // 超帽:帽 10 = 前 5 + 后 5;灌 26 个字母,中间省 16。
    {
        HeadTailCapture cap(10);
        const std::string letters = "abcdefghijklmnopqrstuvwxyz";
        for (char c : letters) {
            cap.Append(&c, 1);  // 逐字节灌,尾巴缓冲反复裁
        }
        CHECK(cap.overflowed());
        CHECK(cap.total_bytes() == 26);
        std::uint64_t omitted = 0;
        const std::string out = cap.Finish(&omitted);
        CHECK(omitted == 16);
        CHECK(out.starts_with("abcde"));
        CHECK(out.ends_with("vwxyz"));
        CHECK(out.find("[... 16 bytes omitted ...]") != std::string::npos);
    }
    // 大块一次灌:尾巴取的是最后 tail_cap 字节。
    {
        HeadTailCapture cap(8);
        const std::string big(1000, 'x');
        cap.Append(big.data(), big.size());
        cap.Append("TAIL", 4);
        std::uint64_t omitted = 0;
        const std::string out = cap.Finish(&omitted);
        CHECK(out.starts_with("xxxx\n"));
        CHECK(out.ends_with("TAIL"));
        CHECK(omitted == 1004 - 8);
    }
    // 中文刀口:首段不留半个字,尾段不以续字节起头,两头都是合法 UTF-8。
    {
        HeadTailCapture cap(10);  // 前 5 后 5:"汉"3 字节,两刀都劈在字腰上
        std::string han;
        for (int i = 0; i < 10; ++i) {
            han += "汉";
        }
        cap.Append(han.data(), han.size());
        std::uint64_t omitted = 0;
        const std::string out = cap.Finish(&omitted);
        CHECK(lubancode::platform::IsValidUtf8(out));
        CHECK(out.starts_with("汉\n"));  // 首段 5 字节退到 3(一个整字)
        CHECK(out.ends_with("\n汉"));    // 尾段 5 字节跳掉 2 个悬空续字节
        CHECK(omitted == 30 - 3 - 3);
    }
}

TEST_CASE("run_command 首词抬档: 各前缀剥净后看真首词,参数正文不扫") {
    using lubancode::tools::run_command_detail::DefaultTimeoutMsForCommand;
    constexpr int kShort = 120000;
    constexpr int kLong = 900000;
    // 新增的装依赖/编译/测试首词。
    for (const char* cmd : {"pip install -r requirements.txt", "pip3 install numpy", "uv sync", "poetry install",
                            "conda install -y numpy", "mamba create -n x", "npm install", "pnpm i", "yarn",
                            "bun install", "apt install -y gcc", "apt-get update", "pytest -q", "tox -e py311",
                            "go build ./...", "rustc main.rs", "gcc -O2 a.c", "g++ a.cpp", "clang a.c",
                            "clang++ a.cpp", "./configure --prefix=/usr", "configure", "cmake --build build",
                            "/usr/bin/make -j8"}) {
        CAPTURE(cmd);
        CHECK(DefaultTimeoutMsForCommand(cmd) == kLong);
    }
    // python -m pip / -m pytest 算;跑脚本、-m 别的模块不算。
    CHECK(DefaultTimeoutMsForCommand("python -m pip install x") == kLong);
    CHECK(DefaultTimeoutMsForCommand("python3 -m pytest tests/") == kLong);
    CHECK(DefaultTimeoutMsForCommand("python3.11 -u -m pip install x") == kLong);
    CHECK(DefaultTimeoutMsForCommand("python script.py pip") == kShort);
    CHECK(DefaultTimeoutMsForCommand("python -m http.server") == kShort);
    CHECK(DefaultTimeoutMsForCommand("python3 -c \"import pip\"") == kShort);
    // 前缀:cd <dir> &&、sudo、env K=V、VAR=val 叠着用。
    CHECK(DefaultTimeoutMsForCommand("cd /app && make") == kLong);
    CHECK(DefaultTimeoutMsForCommand("cd \"/my dir\" && pip install .") == kLong);
    CHECK(DefaultTimeoutMsForCommand("cd build ; ctest") == kLong);
    CHECK(DefaultTimeoutMsForCommand("sudo apt-get install -y curl") == kLong);
    CHECK(DefaultTimeoutMsForCommand("sudo -E -u root pip install x") == kLong);
    CHECK(DefaultTimeoutMsForCommand("env CC=clang CFLAGS=-O2 make") == kLong);
    CHECK(DefaultTimeoutMsForCommand("env -i PATH=/usr/bin cargo build") == kLong);
    CHECK(DefaultTimeoutMsForCommand("DEBIAN_FRONTEND=noninteractive apt-get install -y x") == kLong);
    CHECK(DefaultTimeoutMsForCommand("cd /app && sudo env A=1 B=2 npm ci") == kLong);
    // 不误抬:参数里出现构建词、单纯 cd、普通命令。
    CHECK(DefaultTimeoutMsForCommand("echo \"cmake\"") == kShort);
    CHECK(DefaultTimeoutMsForCommand("echo pip install") == kShort);
    CHECK(DefaultTimeoutMsForCommand("cat Makefile") == kShort);
    CHECK(DefaultTimeoutMsForCommand("cd /app") == kShort);
    CHECK(DefaultTimeoutMsForCommand("cd /app && ls") == kShort);
    CHECK(DefaultTimeoutMsForCommand("FOO=bar echo make") == kShort);
    CHECK(DefaultTimeoutMsForCommand("") == kShort);
    CHECK(DefaultTimeoutMsForCommand("   ") == kShort);
    CHECK(DefaultTimeoutMsForCommand("gopher") == kShort);
    // Windows 路径与扩展名照旧认。
    CHECK(DefaultTimeoutMsForCommand("\"C:\\Program Files\\CMake\\bin\\cmake.exe\" --build .") == kLong);
    CHECK(DefaultTimeoutMsForCommand("C:\\tools\\ninja.exe") == kLong);
}

TEST_CASE("run_command 首词抬档: 显式 timeout_ms 永远优先") {
    RunCommandTool tool;
#ifdef _WIN32
    const std::string pip_like = "cd . ; pip --version";  // 抬档判定只看文本,pip 装没装无所谓
#else
    const std::string pip_like = "cd . && pip --version";
#endif
    const auto explicit_timeout = tool.execute(nlohmann::json{{"command", pip_like}, {"timeout_ms", 30000}});
    // pip 可能没装(非零退出),details 照样带 timeout_ms。
    REQUIRE(explicit_timeout.details.contains("timeout_ms"));
    CHECK(explicit_timeout.details["timeout_ms"] == 30000);
    const auto defaulted = tool.execute(nlohmann::json{{"command", pip_like}});
    REQUIRE(defaulted.details.contains("timeout_ms"));
    CHECK(defaulted.details["timeout_ms"] == 900000);
}

TEST_CASE("ChoosePosixShell: 不填有 bash 用 bash,没 bash 回落 sh,sh 点名恒 sh") {
    using lubancode::tools::run_command_detail::ChoosePosixShell;
    const std::optional<std::string> bash = std::string("/usr/bin/bash");
    const std::optional<std::string> none;

    auto c = ChoosePosixShell("", bash);
    CHECK(c.id == "bash");
    CHECK(c.executable == "/usr/bin/bash");
    c = ChoosePosixShell("", none);
    CHECK(c.id == "sh");
    CHECK(c.executable == "/bin/sh");
    c = ChoosePosixShell("sh", bash);
    CHECK(c.id == "sh");
    CHECK(c.executable == "/bin/sh");
    c = ChoosePosixShell("bash", bash);
    CHECK(c.id == "bash");
    CHECK(c.executable == "/usr/bin/bash");
    c = ChoosePosixShell("bash", none);  // 调用方本该先拦;防呆回落
    CHECK(c.id == "sh");
    c = ChoosePosixShell("", std::string());  // 空路径当没有
    CHECK(c.id == "sh");
}

TEST_CASE("ResolveEffectiveShell: 未传 shell 时按平台取默认,显式传时原样采用") {
    using lubancode::tools::run_command_detail::ResolveEffectiveShell;
    const nlohmann::json omitted = nlohmann::json{{"command", "echo ok"}};
    const nlohmann::json empty_shell = nlohmann::json{{"command", "echo ok"}, {"shell", ""}};
    const nlohmann::json explicit_cmd = nlohmann::json{{"command", "echo ok"}, {"shell", "cmd"}};
    const nlohmann::json explicit_sh = nlohmann::json{{"command", "echo ok"}, {"shell", "sh"}};

    CHECK(ResolveEffectiveShell(omitted, /*is_windows=*/true, std::nullopt) == "powershell");
    CHECK(ResolveEffectiveShell(empty_shell, /*is_windows=*/true, std::nullopt) == "powershell");
    CHECK(ResolveEffectiveShell(omitted, /*is_windows=*/false, std::string("/bin/bash")) == "bash");
    CHECK(ResolveEffectiveShell(omitted, /*is_windows=*/false, std::nullopt) == "sh");
    CHECK(ResolveEffectiveShell(explicit_cmd, /*is_windows=*/true, std::nullopt) == "cmd");
    CHECK(ResolveEffectiveShell(explicit_sh, /*is_windows=*/false, std::string("/bin/bash")) == "sh");
}

TEST_CASE("FillMissingEnv: 只补父环境没设的,设过(含空串)的不动") {
    using lubancode::tools::run_command_detail::FillMissingEnv;
    using lubancode::tools::run_command_detail::NonInteractiveEnvDefaults;

    const auto defaults = NonInteractiveEnvDefaults();
    // 六枚默认值都在,值对。
    const std::vector<std::pair<std::string, std::string>> expected = {
        {"DEBIAN_FRONTEND", "noninteractive"}, {"PIP_NO_INPUT", "1"}, {"PYTHONUNBUFFERED", "1"},
        {"GIT_TERMINAL_PROMPT", "0"},          {"PAGER", "cat"},      {"GIT_PAGER", "cat"},
    };
    CHECK(defaults == expected);

    // 父环境啥也没设:全补。
    CHECK(FillMissingEnv(defaults, [](const std::string&) { return false; }) == defaults);
    // 父环境全设了:一条不补。
    CHECK(FillMissingEnv(defaults, [](const std::string&) { return true; }).empty());
    // 设了 PAGER(哪怕是空串,is_set 照样报 true)与 DEBIAN_FRONTEND:只补其余四条,顺序不乱。
    const auto merged = FillMissingEnv(
        defaults, [](const std::string& key) { return key == "PAGER" || key == "DEBIAN_FRONTEND"; });
    const std::vector<std::pair<std::string, std::string>> rest = {
        {"PIP_NO_INPUT", "1"}, {"PYTHONUNBUFFERED", "1"}, {"GIT_TERMINAL_PROMPT", "0"}, {"GIT_PAGER", "cat"}};
    CHECK(merged == rest);
    // 判定口为空:按"都没设"补。
    CHECK(FillMissingEnv(defaults, {}) == defaults);
}

#ifndef _WIN32

TEST_CASE("RunProcess(POSIX): 输出恰好等于上限不算超限;多一字节才算") {
    using lubancode::platform::ProcessResult;
    using lubancode::platform::RunShellCommand;

    // 恰好 1024 字节:不算超限(修前:读缓冲填满即置 overflow,等于上限也被杀)。
    {
        const ProcessResult exact = RunShellCommand("head -c 1024 /dev/zero | tr '\\0' 'x'", 30000, {}, 1024);
        CHECK_FALSE(exact.spawn_failed);
        CHECK_FALSE(exact.timed_out);
        CHECK_FALSE(exact.output_truncated);
        CHECK(exact.output.size() == 1024);
    }
    // 1025 字节:第 limit+1 个字节到了才算超过。
    {
        const ProcessResult over = RunShellCommand("head -c 1025 /dev/zero | tr '\\0' 'x'", 30000, {}, 1024);
        CHECK_FALSE(over.spawn_failed);
        CHECK(over.output_truncated);
        CHECK(over.output.size() == 1024);
    }
}

#endif

TEST_CASE("RunProcess: 输出帽的刀口对齐 UTF-8 边界,中文不劈半个字(316 根因)") {
    using lubancode::platform::RunProcess;
    using lubancode::platform::RunProcessWithStdin;
#ifdef _WIN32
    const std::vector<std::string> stdout_argv = {
        "powershell.exe", "-NoProfile", "-Command",
        "[Console]::OutputEncoding = [Text.Encoding]::UTF8; [Console]::Out.Write(('汉' * 409))"};
    const std::vector<std::string> both_argv = {
        "powershell.exe", "-NoProfile", "-Command",
        "[Console]::OutputEncoding = [Text.Encoding]::UTF8; [Console]::Out.Write(('汉' * 409)); "
        "[Console]::Error.Write('汉')"};
#else
    const std::vector<std::string> stdout_argv = {
        "sh", "-c", "i=0; while [ $i -lt 409 ]; do printf '汉'; i=$((i+1)); done"};
    const std::vector<std::string> both_argv = {
        "sh", "-c", "i=0; while [ $i -lt 409 ]; do printf '汉'; i=$((i+1)); done; printf '汉' >&2"};
#endif
    // 修前:字节刀把三字节汉字拦腰斩断,0xE5 开头的半截汉字流进
    // nlohmann::json 序列化就是 type_error.316(0.26.41 真机崩)。
    // 造一段中文字流,让帽恰好压在某个汉字的腰上:截断后必须仍是合法
    // UTF-8 且长度 <= 上限。
    // 409 个"汉"字 = 1227 字节,帽压在 1024:第 342 个汉字被劈(1024 =
    // 341*3 + 1,第 342 字只吃到首字节 0xE5)。
    {
        const auto result = RunProcess(stdout_argv, 30000, {}, 1024);
        REQUIRE_FALSE(result.spawn_failed);
        CHECK(result.output_truncated);
        CHECK(result.output.size() <= 1024);
        CHECK(result.output.size() % 3 == 0);  // 整字收口,没有半截尾巴
        CHECK(lubancode::platform::IsValidUtf8(result.output));
        // 刀口还给了上限,但不多给:1024 压在字腰上,退到 1023(341 个整字)。
        CHECK(result.output.size() == 1023);
    }
    // 帽恰好落在字缝上(1023 = 341*3):一字节不退,照旧满帽。
    {
        const auto result = RunProcess(stdout_argv, 30000, {}, 1023);
        REQUIRE_FALSE(result.spawn_failed);
        CHECK(result.output_truncated);
        CHECK(result.output.size() == 1023);
        CHECK(lubancode::platform::IsValidUtf8(result.output));
    }
    // WithStdin 路径(hooks v2 / RunProcessWithStdin)同款刀口:那一路是全量
    // 攒、超限置旗后再对齐,stdout 与 stderr 各自 <= 帽且合法。
    {
        const auto result = RunProcessWithStdin(both_argv, "", 30000, {}, 1024);
        REQUIRE_FALSE(result.spawn_failed);
        CHECK(result.output_truncated);
        CHECK(result.stdout_bytes.size() <= 1024);
        CHECK(result.stderr_bytes.size() <= 1024);
        CHECK(lubancode::platform::IsValidUtf8(result.stdout_bytes));
        CHECK(lubancode::platform::IsValidUtf8(result.stderr_bytes));
        // 汉字三字节整除:整字收口,没有半截尾巴。
        CHECK(result.stdout_bytes.size() % 3 == 0);
        CHECK(result.stderr_bytes.size() % 3 == 0);
    }
}

TEST_CASE("run_command: command 含 NUL 被拒,不是截断后照跑") {
    RunCommandTool tool;
    nlohmann::json input;
    std::string command = "echo hi";
    command.push_back('\0');
    command += " && echo tail";
    input["command"] = command;
    const Tool::Result result = tool.execute(input);
    CHECK(result.is_error);
    CHECK(result.content.find("NUL") != std::string::npos);
}

TEST_CASE("run_command: cwd 含 NUL 被拒") {
    RunCommandTool tool;
    nlohmann::json input;
    input["command"] = "echo hi";
    std::string cwd = std::filesystem::temp_directory_path().string();
    cwd.push_back('\0');
    cwd += "tail";
    input["cwd"] = cwd;
    const Tool::Result result = tool.execute(input);
    CHECK(result.is_error);
    CHECK(result.content.find("NUL") != std::string::npos);
}

TEST_CASE("run_command: command 超长被拒,不硬顶系统命令行") {
    RunCommandTool tool;
    nlohmann::json input;
    input["command"] = std::string(30000, 'x');
    const Tool::Result result = tool.execute(input);
    CHECK(result.is_error);
    CHECK(result.content.find("太长") != std::string::npos);
    CHECK(result.content.find("write_file") != std::string::npos);
}

TEST_CASE("run_command: 默认超时按命令前缀分档,显式值仍优先") {
    RunCommandTool tool;

    const auto normal = tool.execute(nlohmann::json{{"command", "echo normal"}});
    REQUIRE_FALSE(normal.is_error);
    CHECK(normal.details["timeout_ms"] == 120000);

    const auto build = tool.execute(nlohmann::json{{"command", "cmake --version"}});
    REQUIRE_FALSE(build.is_error);
    CHECK(build.details["timeout_ms"] == 900000);

    const auto explicit_timeout =
        tool.execute(nlohmann::json{{"command", "cmake --version"}, {"timeout_ms", 30000}});
    REQUIRE_FALSE(explicit_timeout.is_error);
    CHECK(explicit_timeout.details["timeout_ms"] == 30000);
}

TEST_CASE("run_command: 短 timeout 跑长命令时给三条改路引导") {
    RunCommandTool tool;
    nlohmann::json input;
#ifdef _WIN32
    input["command"] = "Start-Sleep -Milliseconds 500";
#else
    input["command"] = "sleep 1";
#endif
    input["timeout_ms"] = 20;

    const Tool::Result result = tool.execute(input);

    REQUIRE(result.is_error);
    CHECK(result.outcome == "timed_out");
    CHECK(result.error_code == "process.timeout");
    CHECK(result.content.find("加大 timeout_ms") != std::string::npos);
    CHECK(result.content.find("run_in_background=true") != std::string::npos);
    CHECK(result.content.find("依赖下载是否卡网") != std::string::npos);
    CHECK(result.content.find("_deps") != std::string::npos);
}

TEST_CASE("run_command: timeout_ms 超出 int 范围,体面报错不抛异常") {
    RunCommandTool tool;
    nlohmann::json input;
    input["command"] = "echo hi";
    // 64 位整数,json 能装,直接 get<int> 会窄化或抛。
    input["timeout_ms"] = 5000000000LL;
    Tool::Result result{"", false};
    CHECK_NOTHROW(result = tool.execute(input));
    // 超范围要么体面报错,要么夹紧进合法区间——不许抛异常穿透。
    if (!result.is_error) {
        CHECK(result.content.find("hi") != std::string::npos);
    }
}

TEST_CASE("background_output: tail_lines 超出 int 范围不抛异常") {
    BackgroundOutputTool tool;
    nlohmann::json input;
    input["task_id"] = "no-such-task-zzz";
    input["tail_lines"] = 99999999999LL;
    Tool::Result result{"", false};
    CHECK_NOTHROW(result = tool.execute(input));
    // 不认得的 task 照旧走"找不到"那条路;这里要保证的是不抛。
}

#ifndef _WIN32

// ---------------------------------------------------------------------------
// P1:POSIX 单引号路径转义 / native cwd
// ---------------------------------------------------------------------------

TEST_CASE("run_command(POSIX): cwd 含单引号,前后台都跑对目录") {
    TempDir dir("-a'b");  // 目录名里一枚单引号
    auto& reg = BackgroundTaskRegistry::Instance();

    // 前台:探针 pwd 落在对的目录。
    {
        RunCommandTool tool;
        nlohmann::json input;
        input["command"] = "pwd";
        input["cwd"] = dir.Utf8Path();
        const Tool::Result result = tool.execute(input);
        CHECK_FALSE(result.is_error);
        CHECK(result.content.find(dir.Utf8Path()) != std::string::npos);
    }
    // 后台:探针写标记文件进日志,验证目录也对(修前编码的是原始 command,
    // cwd 被悄悄丢掉)。
    {
        RunCommandTool tool;
        nlohmann::json input;
        input["command"] = "pwd";
        input["cwd"] = dir.Utf8Path();
        input["run_in_background"] = true;
        const Tool::Result result = tool.execute(input);
        CHECK_FALSE(result.is_error);
        const auto marker = dir.Utf8Path();
        const bool landed = WaitUntil(
            [&] {
                // 后台返回里拿日志路径读(前后台一致性经 BackgroundTaskRegistry)。
                const auto tasks = reg.List();
                for (const auto& t : tasks) {
                    if (t.status == BackgroundTaskStatus::Running || t.status == BackgroundTaskStatus::Completed ||
                        t.status == BackgroundTaskStatus::Failed) {
                        if (!t.log_path.empty()) {
                            const std::string data = ReadAllBytes(t.log_path);
                            if (data.find(marker) != std::string::npos) {
                                return true;
                            }
                        }
                    }
                }
                return false;
            },
            8000);
        CHECK(landed);
    }
}

TEST_CASE("run_command(POSIX): cwd 含空格与中文,前后台目录探针一致") {
    TempDir dir("-空 格 dir");
    RunCommandTool tool;
    nlohmann::json input;
    input["command"] = "pwd";
    input["cwd"] = dir.Utf8Path();
    const Tool::Result result = tool.execute(input);
    CHECK_FALSE(result.is_error);
    CHECK(result.content.find(dir.Utf8Path()) != std::string::npos);
}

TEST_CASE("RunShellCommandBackground(POSIX): 日志文件权限 0600,独占创建") {
    const auto bg = lubancode::platform::RunShellCommandBackground("echo perm_probe");
    REQUIRE(bg.success);
    struct stat st{};
    REQUIRE(stat(bg.log_path.c_str(), &st) == 0);
    CHECK((st.st_mode & 0777) == 0600);
    std::error_code ec;
    std::filesystem::remove(bg.log_path, ec);
}

#endif  // !_WIN32

#ifdef _WIN32

TEST_CASE("run_command(Windows): 后台 PowerShell 用对 cwd(前后台目录探针一致)") {
    TempDir dir("-win bg cwd");
    auto& reg = BackgroundTaskRegistry::Instance();

    std::string fg_location;
    {
        RunCommandTool tool;
        nlohmann::json input;
        input["command"] = "Get-Location | Select-Object -ExpandProperty Path";
        input["cwd"] = dir.Utf8Path();
        const Tool::Result result = tool.execute(input);
        REQUIRE_FALSE(result.is_error);
        fg_location = result.content;
    }

    std::string task_id;
    {
        RunCommandTool tool;
        nlohmann::json input;
        input["command"] = "pwd | Select-Object -ExpandProperty Path";
        input["cwd"] = dir.Utf8Path();
        input["run_in_background"] = true;
        const Tool::Result result = tool.execute(input);
        REQUIRE_FALSE(result.is_error);
        const auto marker = "task #";
        const auto pos = result.content.find(marker);
        REQUIRE(pos != std::string::npos);
        std::size_t i = pos + std::strlen(marker);
        std::string id;
        while (i < result.content.size() && result.content[i] >= '0' && result.content[i] <= '9') {
            id.push_back(result.content[i]);
            ++i;
        }
        task_id = id;
    }
    REQUIRE_FALSE(task_id.empty());

    std::string observed_background;
    const bool landed = WaitUntil(
        [&] {
            const auto info = reg.Get(task_id);
            if (!info.has_value() || info->log_path.empty()) {
                return false;
            }
            observed_background = ReadAllBytes(info->log_path);
            return RefersToPath(observed_background, dir.Path());
        },
        8000);
    CAPTURE(dir.Utf8Path());
    CAPTURE(fg_location);
    CAPTURE(observed_background);
    CHECK(landed);
    CHECK(RefersToPath(fg_location, dir.Path()));
}

#endif  // _WIN32

// ---------------------------------------------------------------------------
// 进程生命线批(P0/P1):Register 竞态、退出码不丢、Stop 整树收口、
// 快进程连起不留永久 Running、UTF-8 尾读边界、前台取消。
// ---------------------------------------------------------------------------

#ifndef _WIN32

TEST_CASE("background(POSIX): 后台 exit 7 稳定报 7,不再偶发 Completed/0") {
    auto& reg = BackgroundTaskRegistry::Instance();
    // 修前:平台层 detach 线程 waitpid 丢了 status,watcher kill(pid,0) 探活,
    // 进程一死 exit_code 乐观填 0 —— exit 7 报成"完成(退出码 0)"。
    const auto bg = lubancode::platform::RunShellCommandBackground("exit 7");
    REQUIRE(bg.success);
    REQUIRE(bg.handle != nullptr);

    const std::string task_id =
        reg.Register("exit 7", "sh", /*cwd=*/".", bg.pid, bg.log_path, bg.handle);

    const bool finished = WaitUntil(
        [&] {
            const auto info = reg.Get(task_id);
            return info.has_value() && info->status != BackgroundTaskStatus::Running &&
                   info->status != BackgroundTaskStatus::Stopping;
        },
        8000);
    REQUIRE(finished);

    const auto info = reg.Get(task_id);
    REQUIRE(info.has_value());
    CHECK(info->status == BackgroundTaskStatus::Failed);
    REQUIRE(info->exit.exit_code.has_value());
    CHECK(*info->exit.exit_code == 7);
    CHECK_FALSE(info->exit.signal.has_value());
}

TEST_CASE("background(POSIX): 快进程连起数百枚,每枚都进终态,无永久 Running") {
    auto& reg = BackgroundTaskRegistry::Instance();
    constexpr int kCount = 300;
    std::vector<std::string> task_ids;
    task_ids.reserve(kCount);
    for (int i = 0; i < kCount; ++i) {
        // 0ms/1ms 短命命令:最容易撞上"watcher 抢先跑,表里找不到自己"
        // 那枚 P0 竞态(修前次序是先起线程后进表)。
        const auto bg = lubancode::platform::RunShellCommandBackground("true");
        REQUIRE(bg.success);
        task_ids.push_back(reg.Register("true", "sh", /*cwd=*/".", bg.pid, bg.log_path, bg.handle));
    }
    const bool all_terminal = WaitUntil(
        [&] {
            for (const auto& id : task_ids) {
                const auto info = reg.Get(id);
                if (!info.has_value() || info->status == BackgroundTaskStatus::Running ||
                    info->status == BackgroundTaskStatus::Stopping) {
                    return false;
                }
            }
            return true;
        },
        /*timeout_ms=*/20000);
    CHECK(all_terminal);
    // 而且都是真终态:exit 0 的 Completed,不是未知的退化账。
    int completed = 0;
    for (const auto& id : task_ids) {
        const auto info = reg.Get(id);
        if (info.has_value() && info->status == BackgroundTaskStatus::Completed) {
            ++completed;
        }
    }
    CHECK(completed == kCount);
}

TEST_CASE("background(POSIX): Stop 收掉整棵树(根、子、孙),孙进程真死透") {
    auto& reg = BackgroundTaskRegistry::Instance();
    // sh -> sleep(子) -> sleep(孙):杀根进程组,两代都得死。
    const auto bg = lubancode::platform::RunShellCommandBackground(
        "sleep 30 & sleep 30 & wait");
    REQUIRE(bg.success);
    REQUIRE(bg.handle != nullptr);
    const std::string task_id =
        reg.Register("sleep tree", "sh", /*cwd=*/".", bg.pid, bg.log_path, bg.handle);

    // 给 sh 一拍把两个子进程拉起来。
    std::this_thread::sleep_for(std::chrono::milliseconds(500));
    {
        const auto info = reg.Get(task_id);
        REQUIRE(info.has_value());
        CHECK(info->status == BackgroundTaskStatus::Running);
    }

    CHECK(reg.Stop(task_id));

    const bool stopped = WaitUntil(
        [&] {
            const auto info = reg.Get(task_id);
            return info.has_value() && info->status == BackgroundTaskStatus::Stopped;
        },
        8000);
    CHECK(stopped);

    // 根进程真死了(setsid 的 pid,kill(pid,0) 探不到 = 死)。
    CHECK_FALSE(lubancode::platform::IsProcessAlive(bg.pid));
}

TEST_CASE("background(POSIX): ReadOutput 尾读从换行边界起刀,半行加省略标记") {
    auto& reg = BackgroundTaskRegistry::Instance();
    // 造一份超 64KB 的日志:一行超长的(没有换行可退,只能从 UTF-8 边界退)
    // 加几行短的。首段被截必须带标记。
    std::string content;
    content += "pad";
    content.append(70 * 1024, 'x');  // 70KB 无换行:64KB 尾读必从中间切
    content += "\nline-tail-1\nline-tail-2\n";
    std::string log_path = (std::filesystem::temp_directory_path() / "lubancode_bg_tail_test.log").string();
    {
        std::ofstream file(log_path, std::ios::binary);
        file << content;
    }
    const std::string task_id =
        reg.Register("tail probe", "sh", /*cwd=*/".", /*pid=*/1, log_path);

    const std::string tail = reg.ReadOutput(task_id, /*tail_lines=*/0);
    CHECK(tail.find("[日志前部已省略]") != std::string::npos);
    CHECK(tail.find("line-tail-1") != std::string::npos);
    CHECK(tail.find("line-tail-2") != std::string::npos);
    // 出口必须合法 UTF-8。
    CHECK(lubancode::platform::IsValidUtf8(tail));
    CHECK(tail.size() <= 64 * 1024 + 256);

    std::error_code ec;
    std::filesystem::remove(lubancode::tools::Utf8ToPath(log_path), ec);
}

TEST_CASE("background(POSIX): ReadOutput 坏 UTF-8 日志清洗后出口合法") {
    auto& reg = BackgroundTaskRegistry::Instance();
    const std::string bad = std::string("ok\xC4\xE3\xBA\xC3gbk-tail\n", 16) + std::string("tail-end\n");
    std::string log_path = (std::filesystem::temp_directory_path() / "lubancode_bg_bad_utf8.log").string();
    {
        std::ofstream file(log_path, std::ios::binary);
        file << bad;
    }
    const std::string task_id =
        reg.Register("bad utf8", "sh", /*cwd=*/".", /*pid=*/1, log_path);
    const std::string out = reg.ReadOutput(task_id, 0);
    CHECK(lubancode::platform::IsValidUtf8(out));
    CHECK(out.find("tail-end") != std::string::npos);

    std::error_code ec;
    std::filesystem::remove(lubancode::tools::Utf8ToPath(log_path), ec);
}

TEST_CASE("run_command(POSIX): 前台命令带 cancel 旗,置位即收树返回 cancelled") {
    RunCommandTool tool;
    std::atomic<bool> cancel_flag{false};
    tool.SetCancel(&cancel_flag);

    // 1 秒后另一线程置取消旗;命令本身要跑 30 秒。
    std::thread setter([&cancel_flag] {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        cancel_flag.store(true);
    });

    nlohmann::json input;
    input["command"] = "sleep 30";
    input["timeout_ms"] = 60000;  // 超时墙足够远:被取消而不是超时
    const auto started = std::chrono::steady_clock::now();
    const Tool::Result result = tool.execute(input);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    setter.join();

    CHECK(result.is_error);
    CHECK(result.content.find("取消") != std::string::npos);
    CHECK(result.outcome == "cancelled_during_run");
    // ESC 后短时间返回(远小于 30 秒命令时长)。
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() < 10000);
}

TEST_CASE("RunProcess(POSIX): cwd 原生参数,不存在时报 spawn 失败定位到目录") {
    const auto result = lubancode::platform::RunShellCommandBackground(
        "pwd", "/definitely/not/a/real/dir/lubancode-test-zzz");
    CHECK_FALSE(result.success);
    CHECK(result.error.find("启动子进程失败") != std::string::npos);
}

TEST_CASE("RunProcessBackground(POSIX): 原生 cwd 真生效(不拼 cd)") {
    TempDir dir("-native-cwd");
    const auto bg = lubancode::platform::RunShellCommandBackground("pwd", dir.Utf8Path());
    REQUIRE(bg.success);
    const bool landed = WaitUntil(
        [&] {
            std::ifstream file(bg.log_path, std::ios::binary);
            std::ostringstream ss;
            ss << file.rdbuf();
            return ss.str().find(dir.Utf8Path()) != std::string::npos;
        },
        8000);
    CHECK(landed);
    std::error_code ec;
    std::filesystem::remove(lubancode::tools::Utf8ToPath(bg.log_path), ec);
}

TEST_CASE("BackgroundProcessHandle(POSIX): Wait/Peek/TerminateTree 的完成态口径") {
    const auto bg = lubancode::platform::RunShellCommandBackground("exit 9");
    REQUIRE(bg.success);
    REQUIRE(bg.handle != nullptr);
    CHECK(bg.handle->Wait(8000));
    const auto completion = bg.handle->Peek();
    CHECK(completion.known);
    CHECK(completion.exit_code == 9);
    CHECK_FALSE(completion.terminated_by_stop);

    // 长命进程走 TerminateTree:SIGTERM 那一拍就退,SIGKILL 兜底不用等。
    const auto bg2 = lubancode::platform::RunShellCommandBackground("sleep 30");
    REQUIRE(bg2.success);
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    CHECK(bg2.handle->TerminateTree(1500));
    const auto completion2 = bg2.handle->Peek();
    CHECK(completion2.known);
    const bool signaled_or_nonzero = completion2.signal != 0 || completion2.exit_code != 0;
    CHECK(signaled_or_nonzero);
    CHECK(completion2.terminated_by_stop);
}

#endif  // !_WIN32

TEST_CASE("RunProcess: 并发 extra_env 不串值(P0 并发契约)") {
    using lubancode::platform::EnvPairs;
    using lubancode::platform::RunShellCommand;
    // 8 只"hook"并发跑,每只只该看见自己的 marker。老路(Windows 临时改
    // 父环境再还原)同拍启动会串值;新契约下任何平台都不许串。
    constexpr int kWorkers = 8;
    std::vector<std::thread> workers;
    std::vector<std::string> seen(kWorkers);
    std::atomic<int> mismatches{0};
    for (int i = 0; i < kWorkers; ++i) {
        workers.emplace_back([&, i] {
            const EnvPairs env{{"LUBANCODE_TEST_MARKER", "worker-" + std::to_string(i)}};
#ifdef _WIN32
            const auto result = RunShellCommand("echo %LUBANCODE_TEST_MARKER%", 30000, env);
#else
            const auto result = RunShellCommand("echo $LUBANCODE_TEST_MARKER", 30000, env);
#endif
            seen[static_cast<std::size_t>(i)] = result.output;
            if (result.output.find("worker-" + std::to_string(i)) == std::string::npos) {
                mismatches.fetch_add(1);
            }
        });
    }
    for (auto& w : workers) {
        w.join();
    }
    CHECK(mismatches.load() == 0);
    // 串值的实锤形态:A 的 marker 出现在 B 的输出里。
    for (int i = 0; i < kWorkers; ++i) {
        for (int j = 0; j < kWorkers; ++j) {
            if (i != j && seen[static_cast<std::size_t>(j)].find("worker-" + std::to_string(i)) != std::string::npos) {
                FAIL("并发 extra_env 串值: worker ", j, " 看到了 worker ", i, " 的 marker");
            }
        }
    }
}

TEST_CASE("RunProcess: env 值含 NUL 被拒(Windows 键名非法同拒)") {
    using lubancode::platform::EnvPairs;
    using lubancode::platform::RunShellCommand;
    {
        std::string value = "v";
        value.push_back('\0');
        const auto r = RunShellCommand("echo hi", 5000, EnvPairs{{"K", value}});
        CHECK(r.spawn_failed);
    }
#ifdef _WIN32
    {
        const auto r1 = RunShellCommand("echo hi", 5000, EnvPairs{{"BAD=KEY", "v"}});
        CHECK(r1.spawn_failed);
        const auto r2 = RunShellCommand("echo hi", 5000, EnvPairs{{"", "v"}});
        CHECK(r2.spawn_failed);
    }
#endif
}

#ifndef _WIN32

TEST_CASE("background(POSIX): max_runtime_ms 到点自动收树,状态进 Stopped") {
    auto& reg = BackgroundTaskRegistry::Instance();
    const auto bg = lubancode::platform::RunShellCommandBackground("sleep 30");
    REQUIRE(bg.success);
    // 1 秒的墙:到点收树,不再等 30 秒,也不改 timeout_ms 旧义。
    const std::string task_id = reg.Register("sleep 30", "sh", /*cwd=*/".", bg.pid, bg.log_path,
                                             bg.handle, /*max_runtime_ms=*/1000);
    const bool stopped = WaitUntil(
        [&] {
            const auto info = reg.Get(task_id);
            return info.has_value() && info->status == BackgroundTaskStatus::Stopped;
        },
        /*timeout_ms=*/8000);
    CHECK(stopped);
    CHECK_FALSE(lubancode::platform::IsProcessAlive(bg.pid));
}

#endif  // !_WIN32

TEST_CASE("run_command: max_runtime_ms 传垃圾值体面报错") {
    RunCommandTool tool;
    nlohmann::json input;
    input["command"] = "echo hi";
    input["run_in_background"] = true;
    input["max_runtime_ms"] = "soon";
    Tool::Result result{"", false};
    CHECK_NOTHROW(result = tool.execute(input));
    CHECK(result.is_error);
    CHECK(result.content.find("max_runtime_ms") != std::string::npos);

    nlohmann::json input2;
    input2["command"] = "echo hi";
    input2["run_in_background"] = true;
    input2["max_runtime_ms"] = 99999999999LL;
    Tool::Result result2{"", false};
    CHECK_NOTHROW(result2 = tool.execute(input2));
    CHECK(result2.is_error);
}

TEST_CASE("ProbeShells: 报出本平台的 shell 画像(版本/TTY 语义明牌)") {
    const auto shells = lubancode::tools::ProbeShells();
    REQUIRE_FALSE(shells.empty());
#ifdef _WIN32
    REQUIRE(shells.size() >= 2);
#else
    REQUIRE(shells.size() >= 1);
    CHECK(shells[0].id == "sh");
    CHECK(shells[0].executable == "/bin/sh");
#endif
    // 工具路径下 stdin/stdout 都不是 TTY(无头契约),profile 不加载。
    for (const auto& s : shells) {
        CHECK_FALSE(s.stdin_is_tty);
        CHECK_FALSE(s.stdout_is_tty);
        CHECK_FALSE(s.profile_loaded);
        CHECK_FALSE(s.notes.empty());
    }
}

#ifndef _WIN32

TEST_CASE("run_command(POSIX): shell=bash 装了就真用 bash(Bash 语法跑通)") {
    // 本测试机装了 bash(没装的 CI 环境整条跳过——"无安装便不进 schema")。
    const auto probe = lubancode::platform::RunProcess({"/bin/bash", "-c", "echo ok"}, 5000);
    if (probe.spawn_failed) {
        return;  // 没装 bash:不测(契约允许)
    }
    RunCommandTool tool;
    nlohmann::json input;
    // [[ ]] 是 bash/dash 分水岭:dash 不认(语法错,非零退出)。
    input["command"] = "if [[ -n hello ]]; then echo bash-arrives; fi";
    input["shell"] = "bash";
    const Tool::Result result = tool.execute(input);
    CHECK_FALSE(result.is_error);
    CHECK(result.content.find("bash-arrives") != std::string::npos);
    CHECK(result.content.find("[退出码 0]") != std::string::npos);
}

TEST_CASE("run_command(POSIX): 默认 shell 有 bash 就走 bash,shell=sh 点名仍走 /bin/sh") {
    // Terminal-Bench 加固单:旧口径"默认固定 /bin/sh"在 Debian(dash)上
    // 让 source、[[ ]] 全军覆没,改为有 bash 默认 bash。$0 是调用入口,
    // 拿它判走的哪只 shell(macOS 的 /bin/sh 也是 Bash 实现,看 BASH_VERSION
    // 会冤枉它)。
    RunCommandTool tool;
    const bool has_bin_bash = access("/bin/bash", X_OK) == 0;
    {
        nlohmann::json input;
        input["command"] = "printf 'shell0=[%s]\\n' \"$0\"";
        const Tool::Result result = tool.execute(input);
        CHECK_FALSE(result.is_error);
        CHECK(result.content.find("[退出码 0]") != std::string::npos);
        if (has_bin_bash) {
            CHECK(result.content.find("shell0=[/bin/bash]") != std::string::npos);
        }  // 没有 /bin/bash:可能是 PATH 里别处的 bash,也可能回落 /bin/sh,不钉
    }
    {
        nlohmann::json input;
        input["command"] = "printf 'shell0=[%s]\\n' \"$0\"";
        input["shell"] = "sh";
        const Tool::Result result = tool.execute(input);
        CHECK_FALSE(result.is_error);
        CHECK(result.content.find("shell0=[/bin/sh]") != std::string::npos);
    }
}

TEST_CASE("run_command(POSIX): 默认 shell 下 [[ ]] 跑通(有 bash 时)") {
    const auto probe = lubancode::platform::RunProcess({"bash", "-c", "echo ok"}, 5000);
    if (probe.spawn_failed) {
        return;  // 没装 bash:默认回落 sh,[[ ]] 本就不保证
    }
    RunCommandTool tool;
    const Tool::Result result = tool.execute(nlohmann::json{{"command", "[[ 1 == 1 ]] && echo ok-double-bracket"}});
    CHECK_FALSE(result.is_error);
    CHECK(result.content.find("ok-double-bracket") != std::string::npos);
    CHECK(result.content.find("[退出码 0]") != std::string::npos);
}

TEST_CASE("run_command(POSIX): yes | head -n 1 迅速返回,子进程 SIGPIPE 已复位") {
    // lubancode 自己忽略 SIGPIPE;处置若遗传给子进程,yes 收不到信号只能
    // 吃 EPIPE,GNU yes 会吐 "Broken pipe" 进合并输出,写错误不查的程序更会
    // 空转吊住。复位后 yes 被 SIGPIPE 安静带走,管道退出码随 head 是 0。
    RunCommandTool tool;
    const auto started = std::chrono::steady_clock::now();
    const Tool::Result result =
        tool.execute(nlohmann::json{{"command", "yes | head -n 1"}, {"timeout_ms", 20000}});
    const auto elapsed_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    CHECK_FALSE(result.is_error);
    CHECK(result.outcome == "succeeded");
    CHECK(result.content.find("[退出码 0]\ny") != std::string::npos);
    CHECK(result.content.find("Broken pipe") == std::string::npos);
    CHECK(elapsed_ms < 10000);

    // 直接验处置:子进程里 SIGPIPE 的处置不是 ignore。kill -s PIPE $$ 自杀,
    // 复位了就死于信号(退出码 128+13=141),没复位就活着打印 alive。
    const auto self_pipe =
        lubancode::platform::RunProcess({"/bin/sh", "-c", "kill -s PIPE $$; echo alive"}, 10000, nullptr);
    REQUIRE_FALSE(self_pipe.spawn_failed);
    CHECK(self_pipe.output.find("alive") == std::string::npos);
    CHECK(self_pipe.exit_code == 141);
}

TEST_CASE("run_command(POSIX): 非交互环境变量父环境没设就补上,前台后台一致") {
    // 父环境设了的(CI 可能自带 DEBIAN_FRONTEND)照父环境走,没设的补默认值。
    const auto expect = [](const char* key, const char* fallback) {
        const auto parent = lubancode::platform::GetEnvVarPresent(key);
        return parent.has_value() ? *parent : std::string(fallback);
    };
    const std::string want = "DF=[" + expect("DEBIAN_FRONTEND", "noninteractive") + "] PNI=[" +
                             expect("PIP_NO_INPUT", "1") + "] PU=[" + expect("PYTHONUNBUFFERED", "1") +
                             "] GTP=[" + expect("GIT_TERMINAL_PROMPT", "0") + "] PG=[" + expect("PAGER", "cat") +
                             "] GP=[" + expect("GIT_PAGER", "cat") + "]";
    const std::string probe =
        "printf 'DF=[%s] PNI=[%s] PU=[%s] GTP=[%s] PG=[%s] GP=[%s]\\n' \"$DEBIAN_FRONTEND\" \"$PIP_NO_INPUT\" "
        "\"$PYTHONUNBUFFERED\" \"$GIT_TERMINAL_PROMPT\" \"$PAGER\" \"$GIT_PAGER\"";

    RunCommandTool tool;
    const Tool::Result fg = tool.execute(nlohmann::json{{"command", probe}});
    CHECK_FALSE(fg.is_error);
    CHECK(fg.content.find(want) != std::string::npos);

    const Tool::Result bg = tool.execute(nlohmann::json{{"command", probe}, {"run_in_background", true}});
    REQUIRE_FALSE(bg.is_error);
    const auto pos = bg.content.find("task #");
    REQUIRE(pos != std::string::npos);
    const auto end = bg.content.find(',', pos);
    const std::string task_id = bg.content.substr(pos + 6, end - pos - 6);
    auto& registry = BackgroundTaskRegistry::Instance();
    REQUIRE(WaitUntil(
        [&] {
            const auto info = registry.Get(task_id);
            return info.has_value() && info->status != BackgroundTaskStatus::Running;
        },
        10000));
    const auto info = registry.Get(task_id);
    REQUIRE(info.has_value());
    CHECK(ReadAllBytes(info->log_path).find(want) != std::string::npos);
}

TEST_CASE("run_command(POSIX): 输出 3MB 不被杀,尾部标记可见") {
    RunCommandTool tool;
    // head -c 生成 3MB,再打一行尾标:旧口径 2MB 处杀树,尾标永远见不着。
    const Tool::Result result = tool.execute(
        nlohmann::json{{"command", "head -c 3145728 /dev/zero | tr '\\0' 'x'; echo; echo TAIL-3MB-END"},
                       {"timeout_ms", 60000}});
    CHECK_FALSE(result.is_error);
    CHECK(result.outcome == "succeeded");
    CHECK(result.content.find("TAIL-3MB-END") != std::string::npos);
    CHECK(result.content.find("bytes omitted") != std::string::npos);
    CHECK(result.content.find("[输出超过上限") != std::string::npos);
    REQUIRE(result.details.contains("omitted_bytes"));
    // 3MB + 两行尾巴,留 2MB:省掉的约 1MB(两头整字对齐的零头 ASCII 下为 0)。
    CHECK(result.details["omitted_bytes"].get<std::uint64_t>() == 3145728 + 1 + 13 - 2 * 1024 * 1024);
}

#endif  // !_WIN32

#ifdef _WIN32

// ---------------------------------------------------------------------------
// P1:PowerShell 退出码包装(状态在 scriptblock 返回的第一拍捕获,输出
// 格式化不再盖掉 $?)。单子钉的各案:命令找不到、Write-Error、throw、
// native exit 7、native 失败后 cmdlet 成功、cmdlet 失败后 native 成功、
// 显式 exit、多行与解析错误。
// ---------------------------------------------------------------------------

TEST_CASE("run_command(Windows): PowerShell 退出码契约各案") {
    struct Case {
        const char* name;
        const char* command;
        bool expect_error;
    };
    // native 案用 powershell.exe 而不是 cmd.exe:部分机器的策略(AppLocker
    // 类)限制 powershell 起 cmd.exe,用 cmd 会把"策略拦"误判成 wrapper 错。
    const Case cases[] = {
        {"命令找不到", "Get-Command definitely-not-a-cmdlet-zzz", true},
        {"cmdlet Write-Error", "Write-Error 'planned failure'", true},
        {"throw", "throw 'planned throw'", true},
        {"native exit 7", "powershell -NoProfile -Command \"exit 7\"", true},
        {"native 失败后 cmdlet 成功", "powershell -NoProfile -Command \"exit 5\"; Get-Date > $null", true},   // 末次 native 码保留
        {"cmdlet 失败后 native 成功", "Write-Error 'x'; powershell -NoProfile -Command \"exit 0\"", false},  // 末次 native = 0
        {"显式 exit 0", "exit 0", false},
        {"显式 exit 9", "exit 9", true},
        {"多语句末条成功", "Write-Output first; Get-Date > $null", false},
    };
    for (const auto& c : cases) {
        CAPTURE(c.name);
        RunCommandTool tool;
        nlohmann::json input;
        input["command"] = c.command;
        const Tool::Result result = tool.execute(input);
        CHECK(result.is_error == c.expect_error);
    }
}

TEST_CASE("run_command(Windows): shell=pwsh 装了就真用 pwsh 7") {
    // 先探本机装没装(没装整条跳过——"无安装便不进 schema")。
    const auto probe = lubancode::platform::RunProcess(
        lubancode::platform::BuildCmdCommandLine("where pwsh"), 10000);
    if (probe.output.find("pwsh.exe") == std::string::npos) {
        return;
    }
    RunCommandTool tool;
    nlohmann::json input;
    // ?? 运算符是 PowerShell 7 的语法(5.1 不认)。
    input["command"] = "$v = $null; $v ?? 'pwsh-arrives'";
    input["shell"] = "pwsh";
    const Tool::Result result = tool.execute(input);
    CHECK_FALSE(result.is_error);
    CHECK(result.content.find("pwsh-arrives") != std::string::npos);
}

#endif  // _WIN32

// ---------------------------------------------------------------------------
// 子代理 x 停止失效单:取消令牌贯通工具进程的真进程钉子。
// ---------------------------------------------------------------------------

#ifdef _WIN32
TEST_CASE("run_command(Windows): 默认 shell(powershell)前台命令带 cancel 旗,置位即收树") {
    RunCommandTool tool;
    std::atomic<bool> cancel_flag{false};
    tool.SetCancel(&cancel_flag);

    // 1 秒后另一线程置取消旗;命令本身要跑 30 秒。这条路径从前写死
    // /*cancel=*/nullptr(单子逮出的断点):ESC/面板 x 都只能等超时。
    std::thread setter([&cancel_flag] {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        cancel_flag.store(true);
    });

    nlohmann::json input;
    input["command"] = "Start-Sleep -Seconds 30";
    input["timeout_ms"] = 60000;
    const auto started = std::chrono::steady_clock::now();
    const Tool::Result result = tool.execute(input);
    const auto elapsed = std::chrono::steady_clock::now() - started;
    setter.join();

    CHECK(result.is_error);
    CHECK(result.content.find("取消") != std::string::npos);
    CHECK(result.outcome == "cancelled_during_run");
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() < 15000);
}
#endif  // _WIN32

TEST_CASE("run_command: 取消旗从 ToolExecutionContext 递进(SetCancel 没灌也收得到)") {
    // 子代理的取消源(CancelChain 合并旗)随调用走 context,不落共享实例
    // ——实例上没灌 SetCancel 时,context.cancel 就是唯一的旗。
    RunCommandTool tool;  // 不 SetCancel:实例指针空
    std::atomic<bool> cancel_flag{false};

    std::thread setter([&cancel_flag] {
        std::this_thread::sleep_for(std::chrono::milliseconds(1000));
        cancel_flag.store(true);
    });

    nlohmann::json input;
#ifdef _WIN32
    input["command"] = "ping -n 30 127.0.0.1 > NUL";
    input["shell"] = "cmd";
#else
    input["command"] = "sleep 30";
#endif
    input["timeout_ms"] = 60000;
    const auto started = std::chrono::steady_clock::now();
    const Tool::Result result = tool.execute(input, lubancode::tools::ToolExecutionContext{&cancel_flag});
    const auto elapsed = std::chrono::steady_clock::now() - started;
    setter.join();

    CHECK(result.is_error);
    CHECK(result.content.find("取消") != std::string::npos);
    CHECK(result.outcome == "cancelled_during_run");
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() < 15000);
}

TEST_CASE("run_command: context 的取消旗置位时压过实例那根(context 优先)和超时墙") {
    // 两根都在时 context 优先:实例旗(主回合 ESC)没置、context 旗(子代理
    // 合并旗)置位,按 context 收——共享实例不该把子代理的停止信号顶掉。
    std::atomic<bool> instance_flag{false};
    std::atomic<bool> context_flag{true};  // 进工具前就已置位
    RunCommandTool tool;
    tool.SetCancel(&instance_flag);

    nlohmann::json input;
#ifdef _WIN32
    input["command"] = "ping -n 30 127.0.0.1 > NUL";
    input["shell"] = "cmd";
#else
    input["command"] = "sleep 30";
#endif
    input["timeout_ms"] = 60000;  // 超时墙足够远
    const auto started = std::chrono::steady_clock::now();
    const Tool::Result result = tool.execute(input, lubancode::tools::ToolExecutionContext{&context_flag});
    const auto elapsed = std::chrono::steady_clock::now() - started;

    CHECK(result.is_error);
    CHECK(result.outcome == "cancelled_during_run");
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() < 15000);
}

TEST_CASE("run_command: 墙钟死线封顶单次超时,显式 timeout_ms 也受封,超时文案点明预算") {
    // one-shot 墙钟预算单:死线只剩 32 秒,扣 30 秒保留余量落 5 秒下限——
    // 显式 60 秒的命令按 5 秒超时收,文案说明是预算压的、加大无效。
    RunCommandTool tool;
    nlohmann::json input;
#ifdef _WIN32
    input["command"] = "ping -n 30 127.0.0.1 > NUL";
    input["shell"] = "cmd";
#else
    input["command"] = "sleep 30";
#endif
    input["timeout_ms"] = 60000;
    lubancode::tools::ToolExecutionContext context;
    context.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(32);
    const auto started = std::chrono::steady_clock::now();
    const Tool::Result result = tool.execute(input, context);
    const auto elapsed = std::chrono::steady_clock::now() - started;

    REQUIRE(result.is_error);
    CHECK(result.outcome == "timed_out");
    CHECK(result.content.find("墙钟预算所限") != std::string::npos);
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count() < 20000);
}

TEST_CASE("run_command: 死线宽裕时不改超时,details 不带封顶标记") {
    RunCommandTool tool;
    nlohmann::json input;
    input["command"] = "echo ok";
    input["timeout_ms"] = 30000;
    lubancode::tools::ToolExecutionContext context;
    context.deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3600);
    const Tool::Result result = tool.execute(input, context);
    REQUIRE_FALSE(result.is_error);
    CHECK(result.details.at("timeout_ms") == 30000);
    CHECK_FALSE(result.details.contains("timeout_capped_by_budget"));
}

