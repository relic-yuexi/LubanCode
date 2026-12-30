#include "cli/slash_commands.hpp"

#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <map>
#include <optional>
#include <sstream>
#include <string_view>
#include <utility>

#include "cli/i18n.hpp"

namespace lubancode::cli {

namespace {

std::string Trim(const std::string& s) {
    std::size_t begin = 0;
    while (begin < s.size() && std::isspace(static_cast<unsigned char>(s[begin])) != 0) {
        ++begin;
    }
    std::size_t end = s.size();
    while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1])) != 0) {
        --end;
    }
    return s.substr(begin, end - begin);
}

std::string ToLower(const std::string& s) {
    std::string out = s;
    for (char& c : out) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return out;
}

// 从 pos 开始跳过前导空白,取一个"非空白游程"当一个词,pos 挪到词结束后
// 的位置(可能是空白,也可能是字符串末尾)。取不到词(到头了)返回
// std::nullopt,pos 保持不变。跟 istringstream 的 >> 效果一样,但不用忍受
// streampos/tellg() 的边界怪癖,而且用完之后 s.substr(pos) 就是"剩下的
// 原始文本"——extra_body/extra_header 的值就靠这个拿。
std::optional<std::string> NextToken(const std::string& s, std::size_t& pos) {
    std::size_t i = pos;
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])) != 0) {
        ++i;
    }
    if (i >= s.size()) {
        return std::nullopt;
    }
    std::size_t j = i;
    while (j < s.size() && std::isspace(static_cast<unsigned char>(s[j])) == 0) {
        ++j;
    }
    pos = j;
    return s.substr(i, j - i);
}

// 判断以 '/' 开头的首词是不是文件系统路径而非斜杠命令或 Workflow 别名:
// 内建命令全为 [a-z-]+,Workflow 别名(workflow::IsValidAlias)也禁 '/'、'\'、'.'。
// 首词在起首 '/' 之后再含路径分隔符(如 /Users/moon/...、/etc/hosts、//server/share),
// 或是 '/.'、'/..'、带扩展名/点前缀的根级文件(/README.md、/.env),均按普通正文放行,
// 不误判成未知命令。裸敲单个 '/' 仍维持 Unknown。
bool LooksLikeFilesystemPathWord(std::string_view word) {
    if (word.size() <= 1 || word[0] != '/') {
        return false;
    }
    if (word.find_first_of("/\\", 1) != std::string_view::npos) {
        return true;
    }
    if (word == "/." || word == "/..") {
        return true;
    }
    if (word.size() > 2 && word.find('.', 1) != std::string_view::npos) {
        return true;
    }
    return false;
}

}  // namespace

ParsedSlashCommand ParseSlashCommand(const std::string& input) {
    ParsedSlashCommand parsed;

    const std::string trimmed = Trim(input);
    if (trimmed.empty() || trimmed[0] != '/') {
        parsed.command = SlashCommand::NotSlash;
        return parsed;
    }

    const std::size_t space = trimmed.find_first_of(" \t\r\n");
    const std::string word = (space == std::string::npos) ? trimmed : trimmed.substr(0, space);
    const std::string args = (space == std::string::npos) ? "" : Trim(trimmed.substr(space + 1));

    // 认得的词只有词汇表这一份:主名、别名一视同仁,查表前先小写化(大小写
    // 不敏感)。表上查无时先判是不是 POSIX 绝对路径(/Users/... 之类),是路径就
    // 按普通正文(NotSlash)交给对话轮;其余未知 / 词仍是 Unknown,把剥掉 / 的原词
    // 记在 alias_word 里供会话层查 WorkflowCatalog。
    static const std::map<std::string, SlashCommand> kWordLookup = [] {
        std::map<std::string, SlashCommand> lookup;
        for (const SlashCommandDescriptor& descriptor : SlashCommandDescriptors()) {
            lookup["/" + std::string(descriptor.word)] = descriptor.command;
        }
        return lookup;
    }();
    const std::string lower = ToLower(word);
    const auto found = kWordLookup.find(lower);
    if (found != kWordLookup.end()) {
        parsed.raw_word = word;
        parsed.args = args;
        parsed.command = found->second;
    } else if (LooksLikeFilesystemPathWord(word)) {
        parsed.command = SlashCommand::NotSlash;
    } else {
        parsed.raw_word = word;
        parsed.args = args;
        parsed.command = SlashCommand::Unknown;
        parsed.alias_word = word.substr(1);
    }
    return parsed;
}

ParsedProviderCommand ParseProviderCommand(const std::string& args) {
    ParsedProviderCommand parsed;
    std::istringstream input(args);
    std::vector<std::string> words;
    for (std::string word; input >> word;) {
        words.push_back(std::move(word));
    }

    // 裸敲 /provider 与 /provider list 同义，方便查当前端。
    if (words.empty() || (words.size() == 1 && ToLower(words[0]) == "list")) {
        parsed.action = ProviderCommandAction::List;
        return parsed;
    }

    const std::string action = ToLower(words[0]);
    parsed.bad_word = words[0];  // Invalid 时给容错层看的第一词原始拼写
    if (action == "edit") {
        // 容错单:/provider edit <名字> 进向导改旧 provider。裸敲 edit(TTY)
        // 开选择列表;词数超了(3 个及以上)照旧 Invalid,提示走容错短用法。
        if (words.size() == 1) {
            parsed.action = ProviderCommandAction::EditInteractive;
        } else if (words.size() == 2) {
            parsed.action = ProviderCommandAction::Edit;
            parsed.name = words[1];
        }
        return parsed;
    }
    if (action == "test") {
        if (words.size() <= 2) {
            parsed.action = ProviderCommandAction::Test;
            if (words.size() == 2) parsed.name = words[1];  // 空名 = 当前端
        }
        return parsed;
    }
    if (action == "refresh") {
        if (words.size() == 1) parsed.action = ProviderCommandAction::Refresh;
        return parsed;
    }
    if (action == "switch") {
        if (words.size() == 2 || words.size() == 3) {
            parsed.action = ProviderCommandAction::Switch;
            parsed.name = words[1];
            if (words.size() == 3) {
                parsed.model = words[2];
            }
            return parsed;
        }
        if (words.size() == 1) {
            // 裸敲 /provider switch:意图很明白(要换一家),不判 Invalid、不倒
            // 总帮助。TTY 下开选择器,非 TTY 给 switch 专用短用法。
            parsed.action = ProviderCommandAction::SwitchInteractive;
        }
        return parsed;
    }
    if (action == "remove") {
        if (words.size() == 2) {
            parsed.action = ProviderCommandAction::Remove;
            parsed.name = words[1];
        }
        return parsed;
    }
    if (action == "set") {
        // /provider set <名字> <字段> <值...>。字段名不认得也照单全收(留给
        // main.cpp 报"不认得的字段"这种更具体的错误),这里只管拆词——但
        // extra_body/extra_header 这两个字段的"值"不能按空格切词(一坨
        // JSON、或者带空格的头值),得从原始 args 里按位置抠剩下的原文,
        // 所以这里不能只用前面 istringstream 切好的 words,得重新按位置扫
        // 一遍 args。
        std::size_t pos = 0;
        NextToken(args, pos);  // "set" 本身(words[0]),这里只是把 pos 往前挪
        const auto name_tok = NextToken(args, pos);
        const auto field_tok = NextToken(args, pos);
        if (!name_tok.has_value() || !field_tok.has_value()) {
            return parsed;
        }
        const std::string field_lower = ToLower(*field_tok);

        if (field_lower == "extra_body") {
            parsed.action = ProviderCommandAction::Set;
            parsed.name = *name_tok;
            parsed.field = field_lower;
            parsed.value = Trim(args.substr(pos));
            return parsed;
        }
        if (field_lower == "user_agent" || field_lower == "user-agent") {
            parsed.action = ProviderCommandAction::Set;
            parsed.name = *name_tok;
            parsed.field = "user_agent";
            parsed.value = Trim(args.substr(pos));
            return parsed;
        }
        if (field_lower == "extra_header") {
            // header 名字保留原始大小写——HTTP 头名字大小写是用户自己敲的
            // 原样,这一层不该悄悄改掉。
            const auto header_tok = NextToken(args, pos);
            if (!header_tok.has_value()) {
                return parsed;  // 缺 header 名字,词数不够,Invalid
            }
            parsed.action = ProviderCommandAction::Set;
            parsed.name = *name_tok;
            parsed.field = field_lower;
            parsed.header_name = *header_tok;
            parsed.value = Trim(args.substr(pos));
            return parsed;
        }

        // 老字段(目前只有 native_web_search):固定四个词,字段名和值都
        // 小写化,第四个词之后不许再冒出别的词——跟改造前逐字一样,不能
        // 破坏既有单测。
        const auto value_tok = NextToken(args, pos);
        if (!value_tok.has_value()) {
            return parsed;
        }
        std::size_t trailing_pos = pos;
        if (NextToken(args, trailing_pos).has_value()) {
            return parsed;  // 冒出第五个词,词数超了
        }
        parsed.action = ProviderCommandAction::Set;
        parsed.name = *name_tok;
        parsed.field = field_lower;
        parsed.value = ToLower(*value_tok);
        return parsed;
    }
    if (action != "add") {
        return parsed;
    }

    // 裸敲 `/provider add`,或者只给了名字 `/provider add 名字`:进分步向导
    // (main.cpp 走 RunProviderAddWizard)。三个词及以上但凑不满一行式必填
    // 的 <名字> <base_url> <协议> 三项(words.size() 3),不当向导触发——
    // 那是用户敲一行式敲到一半、漏了参数,维持原样 Invalid,提示用法。
    if (words.size() <= 2) {
        parsed.action = ProviderCommandAction::Add;
        parsed.wizard = true;
        if (words.size() == 2) {
            parsed.name = words[1];
        }
        return parsed;
    }
    if (words.size() < 4) {
        return parsed;
    }

    parsed.action = ProviderCommandAction::Add;
    parsed.name = words[1];
    parsed.base_url = words[2];
    parsed.wire = ToLower(words[3]);
    bool saw_key_env = false;
    bool saw_key = false;
    bool saw_model = false;
    bool saw_effort = false;
    bool saw_window = false;
    bool saw_user_agent = false;
    for (std::size_t i = 4; i < words.size();) {
        if (i + 1 >= words.size()) {
            parsed.action = ProviderCommandAction::Invalid;
            return parsed;
        }
        const std::string& option = words[i];
        const std::string& value = words[i + 1];
        if (option == "--key-env" && !saw_key_env) {
            parsed.key_env = value;
            saw_key_env = true;
        } else if (option == "--key" && !saw_key) {
            parsed.key = value;
            saw_key = true;
        } else if (option == "--model" && !saw_model) {
            parsed.model = value;
            saw_model = true;
        } else if (option == "--effort" && !saw_effort) {
            parsed.effort = value;
            saw_effort = true;
        } else if (option == "--window" && !saw_window) {
            parsed.window = value;
            saw_window = true;
        } else if (option == "--user-agent" && !saw_user_agent) {
            parsed.user_agent = value;
            saw_user_agent = true;
        } else {
            parsed.action = ProviderCommandAction::Invalid;
            return parsed;
        }
        i += 2;
    }
    return parsed;
}

bool CanRemoveProvider(const std::string& active_provider, const std::string& name) {
    return active_provider != name;
}

// ---------------------------------------------------------------------------
// /provider 子命令容错(容错单)
// ---------------------------------------------------------------------------

std::vector<std::string> ProviderSubcommands() {
    return {"list", "refresh", "add", "switch", "remove", "set", "edit", "test"};
}

namespace {

// 经典 Levenshtein(两行滚动数组)。子命令最长 7 个字符,直接算全表,不做
// 提前剪枝——量太小,剪枝反倒是噪音。
std::size_t EditDistanceAscii(std::string_view a, std::string_view b) {
    const std::size_t rows = a.size() + 1;
    const std::size_t cols = b.size() + 1;
    std::vector<std::size_t> prev(cols);
    std::vector<std::size_t> curr(cols);
    for (std::size_t j = 0; j < cols; ++j) {
        prev[j] = j;
    }
    for (std::size_t i = 1; i < rows; ++i) {
        curr[0] = i;
        for (std::size_t j = 1; j < cols; ++j) {
            const std::size_t substitution = prev[j - 1] + (a[i - 1] == b[j - 1] ? 0 : 1);
            curr[j] = std::min({prev[j] + 1, curr[j - 1] + 1, substitution});
        }
        prev.swap(curr);
    }
    return prev[cols - 1];
}

}  // namespace

std::optional<std::string> NearestProviderSubcommand(const std::string& word) {
    // 空词/离谱长词不比——它们跟谁都不沾亲。
    if (word.empty() || word.size() > 16) {
        return std::nullopt;
    }
    const std::string lowered = ToLower(word);
    constexpr std::size_t kMaxDistance = 2;
    std::optional<std::string> best;
    std::size_t best_distance = kMaxDistance + 1;
    for (const std::string& candidate : ProviderSubcommands()) {
        // 长度差超过阈值的不用进算法,省一趟 DP。
        if (lowered.size() > candidate.size() + kMaxDistance ||
            candidate.size() > lowered.size() + kMaxDistance) {
            continue;
        }
        const std::size_t distance = EditDistanceAscii(lowered, candidate);
        if (distance < best_distance) {
            best_distance = distance;
            best = candidate;
        }
        // 距离相同不换人:清单序即推荐序,排前面的赢(纯词如 "a" 同时离
        // add/set 两边 2 步,取 add)。
    }
    if (best_distance > kMaxDistance) {
        return std::nullopt;
    }
    return best;
}

std::string ProviderSubcommandUsageLine(const std::string& subcommand) {
    const std::vector<std::string> known = ProviderSubcommands();
    if (std::find(known.begin(), known.end(), subcommand) == known.end()) {
        return std::string();  // 认不得的子命令不编用法,tr 缺键会回 key 本身
    }
    if (subcommand == "switch") {
        return tr("cmd.provider.switch.usage_short");  // 既有键,不另立门户
    }
    return tr("cmd.provider.usage_short." + subcommand);
}

ParsedRecordCommand ParseRecordCommand(const std::string& args) {
    ParsedRecordCommand parsed;
    std::size_t pos = 0;
    const auto action = NextToken(args, pos);
    if (!action.has_value()) {
        parsed.action = RecordCommandAction::Status;  // 裸敲 /record 看状态
        return parsed;
    }
    const std::string verb = ToLower(*action);

    const auto rest = [&]() { return Trim(args.substr(pos)); };

    if (verb == "status") {
        parsed.action = RecordCommandAction::Status;
        return parsed;
    }
    if (verb == "start") {
        const auto name = NextToken(args, pos);
        if (!name.has_value() || NextToken(args, pos).has_value()) {
            return parsed;  // 没名字/名字多于一个词,Invalid
        }
        parsed.action = RecordCommandAction::Start;
        parsed.name = *name;
        return parsed;
    }
    if (verb == "note") {
        // 备注原文整段保留(可以有空格);没正文就 Invalid。
        const std::string text = rest();
        if (!text.empty()) {
            parsed.action = RecordCommandAction::Note;
            parsed.text = text;
        }
        return parsed;
    }
    if (verb == "pause") {
        parsed.action = RecordCommandAction::Pause;
        return parsed;
    }
    if (verb == "resume") {
        parsed.action = RecordCommandAction::Resume;
        return parsed;
    }
    if (verb == "stop") {
        parsed.action = RecordCommandAction::Stop;
        return parsed;
    }
    if (verb == "cancel") {
        parsed.action = RecordCommandAction::Cancel;
        return parsed;
    }
    if (verb == "list") {
        parsed.action = RecordCommandAction::List;
        return parsed;
    }
    if (verb == "discard") {
        const auto id = NextToken(args, pos);
        if (id.has_value() && !NextToken(args, pos).has_value()) {
            parsed.action = RecordCommandAction::Discard;
            parsed.name = *id;
        }
        return parsed;
    }
    if (verb == "install") {
        const auto id = NextToken(args, pos);
        if (!id.has_value()) {
            return parsed;
        }
        parsed.action = RecordCommandAction::Install;
        parsed.name = *id;
        if (const auto where = NextToken(args, pos); where.has_value()) {
            const std::string level = ToLower(*where);
            if (level == "project" || level == "p") {
                parsed.to_project = true;
            } else if (level == "home" || level == "h") {
                parsed.to_project = false;
            } else {
                parsed.action = RecordCommandAction::Invalid;  // 认不得的层级词
                return parsed;
            }
            if (NextToken(args, pos).has_value()) {
                parsed.action = RecordCommandAction::Invalid;  // 冒出第四个词
            }
        }
        return parsed;
    }
    return parsed;  // 认不得的动作,保持 Invalid
}

ParsedInstructionsCommand ParseInstructionsCommand(const std::string& args) {
    ParsedInstructionsCommand parsed;
    const std::string trimmed = Trim(args);

    // 裸敲 /instructions:当前 cwd 的基线链。
    if (trimmed.empty()) {
        parsed.action = InstructionsCommandAction::Baseline;
        return parsed;
    }

    const std::size_t space = trimmed.find_first_of(" \t");
    const std::string first = (space == std::string::npos) ? trimmed : trimmed.substr(0, space);
    const std::string rest = (space == std::string::npos) ? std::string() : Trim(trimmed.substr(space + 1));
    const std::string lower = ToLower(first);
    parsed.bad_word = first;

    if (lower == "reload") {
        // reload 无参;带尾巴按 Invalid(同 /goal status 的取舍)。
        if (!rest.empty()) {
            parsed.action = InstructionsCommandAction::Invalid;
            return parsed;
        }
        parsed.action = InstructionsCommandAction::Reload;
        return parsed;
    }
    if (lower == "path") {
        // 目标路径原样递给 Resolver(相对/绝对、文件/目录都认),这里只
        // 要求非空。
        if (rest.empty()) {
            parsed.action = InstructionsCommandAction::Invalid;
            return parsed;
        }
        parsed.action = InstructionsCommandAction::Path;
        parsed.target = rest;
        return parsed;
    }
    parsed.action = InstructionsCommandAction::Invalid;
    return parsed;
}

ParsedGoalCommand ParseGoalCommand(const std::string& args) {
    ParsedGoalCommand parsed;
    const std::string trimmed = Trim(args);
    // 裸敲 /goal:看账,不发模型。
    if (trimmed.empty()) {
        parsed.action = GoalCommandAction::View;
        return parsed;
    }

    // `--` 消歧:"/goal -- pause all jobs" 里 pause 是正文不是子命令。
    if (trimmed == "--" || trimmed.rfind("-- ", 0) == 0) {
        parsed.dashdash = true;
        parsed.objective = Trim(trimmed.substr(2));
        if (parsed.objective.empty()) {
            parsed.action = GoalCommandAction::Invalid;
            parsed.bad_word = "--";
            return parsed;
        }
        parsed.action = GoalCommandAction::Create;
        return parsed;
    }

    // 第一个词按空白切。
    const std::size_t space = trimmed.find_first_of(" 	");
    const std::string first = (space == std::string::npos) ? trimmed : trimmed.substr(0, space);
    const std::string rest = (space == std::string::npos) ? std::string() : Trim(trimmed.substr(space + 1));
    const std::string lower = ToLower(first);
    parsed.bad_word = first;

    if (lower == "status") {
        // status 无参;带尾巴按 Invalid(避免 "status of migration" 的正文
        // 歧义——要写正文用 `--`)。
        if (!rest.empty()) {
            parsed.action = GoalCommandAction::Invalid;
            return parsed;
        }
        parsed.action = GoalCommandAction::Status;
        return parsed;
    }
    if (lower == "pause") {
        parsed.action = GoalCommandAction::Pause;
        return parsed;
    }
    if (lower == "resume") {
        // /goal resume [iterations=N] [tokens=N] [elapsed_min=N](§4.67 G3
        // 显式加预算):budget_exhausted 的恢复路径。key=value 之外的字
        // 一律 Invalid(不静默吞)。空尾巴 = 纯 resume。
        parsed.action = GoalCommandAction::Resume;
        if (!rest.empty()) {
            std::size_t pos = 0;
            while (pos < rest.size()) {
                const std::size_t space_at = rest.find_first_of(" \t", pos);
                const std::string token = space_at == std::string::npos
                                              ? rest.substr(pos)
                                              : rest.substr(pos, space_at - pos);
                pos = space_at == std::string::npos ? rest.size() : space_at + 1;
                if (token.empty()) continue;
                const std::size_t eq = token.find('=');
                if (eq == std::string::npos) {
                    parsed.action = GoalCommandAction::Invalid;
                    parsed.bad_word = token;
                    return parsed;
                }
                const std::string key = token.substr(0, eq);
                const std::string value_text = token.substr(eq + 1);
                if (value_text.empty() ||
                    value_text.find_first_not_of("0123456789") != std::string::npos) {
                    parsed.action = GoalCommandAction::Invalid;
                    parsed.bad_word = token;
                    return parsed;
                }
                const long long value = std::stoll(value_text);
                if (key == "iterations") {
                    parsed.budget_iterations = static_cast<std::int64_t>(value);
                } else if (key == "tokens") {
                    parsed.budget_tokens = static_cast<std::int64_t>(value);
                } else if (key == "elapsed_min") {
                    // 分钟入参,毫秒落账(§4.67.7 时长帽口径)。
                    parsed.budget_elapsed_ms = static_cast<std::int64_t>(value) * 60 * 1000;
                } else {
                    parsed.action = GoalCommandAction::Invalid;
                    parsed.bad_word = token;
                    return parsed;
                }
            }
        }
        return parsed;
    }
    if (lower == "clear") {
        parsed.action = GoalCommandAction::Clear;
        return parsed;
    }
    if (lower == "edit") {
        // /goal edit -- <text>:-- 后全算正文;不带 -- 时正文若恰以 -- 起
        // (用户想写 "--fix" 这类)不误吞。
        std::string body = rest;
        bool dd = false;
        if (body == "--" || body.rfind("-- ", 0) == 0) {
            dd = true;
            body = Trim(body.substr(2));
        }
        if (body.empty()) {
            parsed.action = GoalCommandAction::Invalid;
            return parsed;
        }
        parsed.action = GoalCommandAction::Edit;
        parsed.objective = body;
        parsed.dashdash = dd;
        return parsed;
    }
    // 其余一切:objective 正文(含以 pause/edit 开头的正文——那是要靠 `--`
    // 之外的普通目标文本,原样收)。
    parsed.action = GoalCommandAction::Create;
    parsed.objective = trimmed;
    return parsed;
}

namespace {
// token 是不是合法 interval 形状(正整数 + m/h/d，单位后到头)。
// 与 runtime::loop::ParseLoopInterval 同规矩，但不引 runtime 头——cli 层
// 零实现依赖，数值校验(1m..7d)这里先验一道，会话层拿
// ParseLoopInterval 再验第二道。
bool LooksLikeLoopIntervalToken(const std::string& token) {
    if (token.size() < 2) {
        return false;
    }
    std::size_t i = 0;
    while (i < token.size() && token[i] >= '0' && token[i] <= '9') {
        ++i;
    }
    if (i == 0 || i + 1 != token.size()) {
        return false;
    }
    const char unit = static_cast<char>(std::tolower(static_cast<unsigned char>(token[i])));
    if (unit != 'm' && unit != 'h' && unit != 'd') {
        return false;
    }
    const std::string digits = token.substr(0, token.size() - 1);
    if (digits.size() > 9) {
        return false;
    }
    const long long value = std::strtoll(digits.c_str(), nullptr, 10);
    if (value <= 0) {
        return false;
    }
    long long seconds = value;
    if (unit == 'm') {
        seconds = value * 60;
    } else if (unit == 'h') {
        seconds = value * 3600;
    } else {
        seconds = value * 86400;
    }
    return seconds >= 60 && seconds <= 604800;  // 1m..7d
}

// token 是不是“长得像 interval 但不合法”(数字起头、后面跟字母):
// 0m/8d/1h30m/30s/超大数——这些明报，不静默当 prompt。
bool LooksLikeBrokenInterval(const std::string& token) {
    // 负数起头(-5m):第二位是数字就算坏 interval(否则可能是普通 "--" 开头的正文,那条路已在前面收过)。
    if (token.size() >= 3 && token[0] == '-' && token[1] >= '0' && token[1] <= '9') {
        return true;
    }
    if (token.empty() || !(token[0] >= '0' && token[0] <= '9')) {
        return false;
    }
    // 数字后跟字母或小数点(0m/8d/1h30m/30s/1.5h/超大数):
    // 这些长得像 interval 但不合法,明报不静默当 prompt。
    const std::size_t digits = token.find_first_not_of("0123456789");
    if (digits == std::string::npos || digits == 0) {
        return false;
    }
    // 数字后恰一个字母且不是 m/h/d(30s/5x):明报。
    // 数字后多个字母(5migrate/5unix):是普通词,不咬。
    // 数字后非字母非数字(1.5h/1h30m 的那个点/字母串):明报。
    const unsigned char c = static_cast<unsigned char>(token[digits]);
    if (std::isalpha(c) != 0) {
        if (token.size() == digits + 1) {
            const char unit = static_cast<char>(std::tolower(c));
            if (unit != 'm' && unit != 'h' && unit != 'd') {
                return true;  // 30s/5x:单位不认
            }
            // 单位是 m/h/d 但数值越界(0m/8d/超大数):明报,
            // 不静默当 prompt。
            if (digits > 9) {
                return true;  // 溢出前先拒
            }
            const long long v = std::strtoll(token.substr(0, digits).c_str(), nullptr, 10);
            long long secs = v;
            if (unit == 'm') {
                secs = v * 60;
            } else if (unit == 'h') {
                secs = v * 3600;
            } else {
                secs = v * 86400;
            }
            return v <= 0 || secs < 60 || secs > 604800;
        }
        // 多个字母:再看后面有没有数字(1h30m 连写报坏;
        // 5migrate 这类普通词不咬)。
        const std::size_t more =
            token.find_first_of("0123456789", digits + 1);
        return more != std::string::npos;
    }
    return c == '.';  // 1.5h
}
}  // namespace

ParsedLoopCommand ParseLoopCommand(const std::string& args) {
    ParsedLoopCommand parsed;
    const std::string trimmed = Trim(args);

    // 裸敲 /loop:默认 10m + loop.md/内置 prompt(裸敲的"创建"语义优先于
    // "列状态";查询统一走 list)。
    if (trimmed.empty()) {
        parsed.action = LoopCommandAction::Create;
        return parsed;
    }

    // `--` 消歧:后面全算 prompt。
    if (trimmed == "--" || trimmed.rfind("-- ", 0) == 0) {
        parsed.dashdash = true;
        parsed.prompt = Trim(trimmed.substr(2));
        if (parsed.prompt.empty()) {
            parsed.action = LoopCommandAction::Invalid;
            parsed.bad_word = "--";
            parsed.error_hint = "-- 后面要有正文";
            return parsed;
        }
        parsed.action = LoopCommandAction::Create;
        return parsed;
    }

    std::size_t pos = 0;
    const auto first = NextToken(args, pos);
    if (!first.has_value()) {
        parsed.action = LoopCommandAction::Create;
        return parsed;
    }
    const std::string lower = ToLower(*first);
    parsed.bad_word = *first;
    const std::string rest = Trim(args.substr(pos));

    // 子命令:严格等于这六个词(status/pause/resume/stop/run 需带目标)。
    if (lower == "list") {
        if (!rest.empty()) {
            parsed.error_hint = "list 不带参数";
            return parsed;
        }
        parsed.action = LoopCommandAction::List;
        return parsed;
    }
    if (lower == "status" || lower == "pause" || lower == "resume" || lower == "stop" ||
        lower == "run") {
        if (rest.empty()) {
            parsed.error_hint = lower + " 要带 task id 或 all";
            return parsed;
        }
        // 目标只收一个词(全 id/裸数字/all);多词当 Invalid(防把 prompt
        // 误吞成 id)。
        std::size_t pos2 = 0;
        const auto target = NextToken(rest, pos2);
        if (!target.has_value() || Trim(rest.substr(pos2)) != "") {
            parsed.error_hint = "目标只收一个 task id 或 all";
            return parsed;
        }
        parsed.task_ref = *target;
        parsed.action = lower == "status" ? LoopCommandAction::Status
                        : lower == "pause" ? LoopCommandAction::Pause
                        : lower == "resume" ? LoopCommandAction::Resume
                        : lower == "stop"  ? LoopCommandAction::Stop
                                            : LoopCommandAction::Run;
        return parsed;
    }

    // interval 形状:LooksLike 且能解出合法值才当间隔;歪形状给 Invalid
    //(用户想写 interval 但写错了,别静默当 prompt)。
    if (LooksLikeLoopIntervalToken(*first)) {
        parsed.interval_text = *first;
        if (!rest.empty() && rest.rfind("-- ", 0) == 0) {
            parsed.dashdash = true;
            parsed.prompt = Trim(rest.substr(3));
        } else if (rest == "--") {
            parsed.error_hint = "-- 后面要有正文";
            return parsed;
        } else {
            parsed.prompt = rest;
        }
        parsed.action = LoopCommandAction::Create;
        return parsed;
    }
    // 数字+错单位/超限这类"像 interval 但不合法"的,明报不静默。
    if (LooksLikeBrokenInterval(*first)) {
        parsed.error_hint = "interval 只认 <正整数>m|h|d,最小 1m,最大 7d";
        return parsed;
    }

    // 其余一切:默认间隔的 prompt 正文。
    parsed.prompt = trimmed;
    parsed.action = LoopCommandAction::Create;
    return parsed;
}

ParsedPlanCommand ParsePlanCommand(const std::string& args) {
    ParsedPlanCommand parsed;
    const std::string trimmed = Trim(args);
    if (trimmed.empty()) {
        parsed.action = PlanCommandAction::Enter;
        return parsed;
    }
    // 第一个词是子命令就分路;认不得的子词按"带正文的规划请求"处理——
    // "/plan 帮我设计缓存层"的正文首个词不是四枚子词,照 EnterWithTask。
    const std::size_t space = trimmed.find_first_of(" \t");
    const std::string first = ToLower(space == std::string::npos ? trimmed : trimmed.substr(0, space));
    if (space == std::string::npos) {
        // 单词:只可能是子命令(带正文至少俩词,正文本身一个词的场合见下)。
        if (first == "status" || first == "off" || first == "review") {
            parsed.action = first == "status"  ? PlanCommandAction::Status
                            : first == "off"   ? PlanCommandAction::Off
                                                 : PlanCommandAction::Review;
            return parsed;
        }
        // 整个 args 是一个词但不是子词:当规划请求正文(如 "/plan 查登录死锁")。
        parsed.action = PlanCommandAction::EnterWithTask;
        parsed.description = trimmed;
        return parsed;
    }
    if (first == "status" || first == "off" || first == "review") {
        // 子词后面还有词:usage 说不过去,Invalid(不悄悄把 "status foo" 当正文)。
        return parsed;
    }
    parsed.action = PlanCommandAction::EnterWithTask;
    parsed.description = trimmed;
    return parsed;
}

namespace {

std::optional<int> ParseSmallPositiveInt(std::string_view text, int min_val, int max_val) {
    if (text.empty()) {
        return std::nullopt;
    }
    long long acc = 0;
    for (const char ch : text) {
        if (ch < '0' || ch > '9') {
            return std::nullopt;
        }
        acc = acc * 10 + (ch - '0');
        if (acc > max_val) {
            return std::nullopt;
        }
    }
    if (acc < min_val || acc > max_val) {
        return std::nullopt;
    }
    return static_cast<int>(acc);
}

bool IsValidForkCutTurnSpec(std::string_view spec) {
    if (spec.empty()) {
        return false;
    }
    if (spec[0] == '-') {
        return ParseSmallPositiveInt(spec.substr(1), 1, 1000000).has_value();
    }
    constexpr std::string_view kTurnPrefix = "turn-";
    if (spec.size() > kTurnPrefix.size() && spec.substr(0, kTurnPrefix.size()) == kTurnPrefix) {
        return ParseSmallPositiveInt(spec.substr(kTurnPrefix.size()), 1, 100000000).has_value();
    }
    return false;
}

}  // namespace

ParsedPersistentCommand ParsePersistentCommand(const std::string& args) {
    ParsedPersistentCommand parsed;
    const std::string trimmed = Trim(args);
    if (trimmed.empty()) {
        parsed.action = PersistentCommandAction::Toggle;
        return parsed;
    }
    std::vector<std::string> words;
    std::size_t pos = 0;
    while (const auto tok = NextToken(trimmed, pos)) {
        words.push_back(*tok);
    }
    if (words.empty()) {
        parsed.action = PersistentCommandAction::Toggle;
        return parsed;
    }

    const std::string first = ToLower(words[0]);
    parsed.bad_word = words[0];
    if (first == "off") {
        if (words.size() == 1) {
            parsed.action = PersistentCommandAction::Off;
        }
        return parsed;
    }
    if (first == "status") {
        if (words.size() == 1) {
            parsed.action = PersistentCommandAction::Status;
        }
        return parsed;
    }
    if (first == "on") {
        if (words.size() == 1) {
            parsed.action = PersistentCommandAction::On;
            return parsed;
        }
        if (words.size() == 3 && ToLower(words[1]) == "--max-nudges") {
            if (const auto val = ParseSmallPositiveInt(words[2], 1, 10)) {
                parsed.action = PersistentCommandAction::On;
                parsed.max_nudges = *val;
            }
            return parsed;
        }
        return parsed;
    }
    if (first == "--max-nudges") {
        if (words.size() == 2) {
            if (const auto val = ParseSmallPositiveInt(words[1], 1, 10)) {
                parsed.action = PersistentCommandAction::Configure;
                parsed.max_nudges = *val;
            }
        }
        return parsed;
    }
    return parsed;
}

ParsedBtwCommand ParseBtwCommand(const std::string& args) {
    ParsedBtwCommand parsed;
    const std::string trimmed = Trim(args);
    if (trimmed.empty()) {
        return parsed;
    }
    std::size_t pos = 0;
    const auto first = NextToken(trimmed, pos);
    if (!first.has_value()) {
        return parsed;
    }
    if (*first == "--") {
        parsed.dashdash = true;
        const std::string rest = Trim(trimmed.substr(pos));
        if (!rest.empty()) {
            parsed.action = BtwCommandAction::Ask;
            parsed.prompt = rest;
        }
        return parsed;
    }
    const std::string rest = Trim(trimmed.substr(pos));
    if (ToLower(*first) == "cancel" && rest.empty()) {
        parsed.action = BtwCommandAction::Cancel;
        return parsed;
    }
    parsed.action = BtwCommandAction::Ask;
    parsed.prompt = trimmed;
    return parsed;
}

ParsedForkCommand ParseForkCommand(const std::string& args) {
    ParsedForkCommand parsed;
    const std::string trimmed = Trim(args);
    if (trimmed.empty()) {
        parsed.valid = true;
        return parsed;
    }
    std::vector<std::string> title_words;
    std::size_t pos = 0;
    while (const auto tok = NextToken(trimmed, pos)) {
        if (*tok == "--") {
            const std::string rest = Trim(trimmed.substr(pos));
            if (!rest.empty()) {
                title_words.push_back(rest);
            }
            break;
        }
        const std::string lower = ToLower(*tok);
        if (lower == "--worktree") {
            parsed.use_worktree = true;
            continue;
        }
        if (lower == "--stay") {
            parsed.stay = true;
            continue;
        }
        if (lower == "--at") {
            const auto spec = NextToken(trimmed, pos);
            if (!spec.has_value()) {
                parsed.error_hint = "--at 需要紧跟回合切点(如 turn-12 或 -1)";
                return parsed;
            }
            const std::string lower_spec = ToLower(*spec);
            if (!IsValidForkCutTurnSpec(lower_spec)) {
                parsed.error_hint = "非法切点 \"" + *spec + "\"(支持 turn-<N> 或 -<K>)";
                return parsed;
            }
            parsed.cut_turn_spec = lower_spec;
            continue;
        }
        if (tok->size() >= 2 && (*tok)[0] == '-' && (*tok)[1] == '-') {
            parsed.error_hint = "未知选项 \"" + *tok + "\"";
            return parsed;
        }
        title_words.push_back(*tok);
    }
    for (std::size_t i = 0; i < title_words.size(); ++i) {
        if (i > 0) {
            parsed.title += ' ';
        }
        parsed.title += title_words[i];
    }
    parsed.valid = true;
    return parsed;
}

bool IsBusyImmediateSlashCommand(const std::string& input) {
    const ParsedSlashCommand slash = ParseSlashCommand(input);
    if (slash.command == SlashCommand::Btw) {
        return true;
    }
    if (slash.command == SlashCommand::Fork) {
        const ParsedForkCommand fork_cmd = ParseForkCommand(slash.args);
        return fork_cmd.valid && fork_cmd.stay;
    }
    return false;
}

// ---------------------------------------------------------------------------
// 命令词汇表(HC-05)
// ---------------------------------------------------------------------------

const std::vector<SlashCommandDescriptor>& SlashCommandDescriptors() {
    // 表序即帮助序:desc_key 非空的行按出现顺序进 AllSlashCommands(帮助、
    // Tab 补全同出那份)。隐藏行(desc_key 空)与纯别名行夹在相关命令旁,
    // 不影响展示序。每枚可执行枚举恰一行主名;Unknown/NotSlash 不是用户
    // 词汇,不进表。
    static const std::vector<SlashCommandDescriptor> table = {
        {SlashCommand::Help, "help", "slash.desc.help", true},
        {SlashCommand::Model, "model", "slash.desc.model", true},
        {SlashCommand::Provider, "provider", "slash.desc.provider", true},
        {SlashCommand::UserAgent, "user-agent", "slash.desc.user_agent", true},
        {SlashCommand::UserAgent, "ua", nullptr, false},
        {SlashCommand::Worktree, "worktree", "slash.desc.worktree", true},
        {SlashCommand::Config, "config", "slash.desc.config", true},
        {SlashCommand::Update, "update", "slash.desc.update", true},
        {SlashCommand::Init, "init", "slash.desc.init", true},
        // AGENTS.md 作用域单 P1:正门(裸敲/path <路径>/reload 的二级解析
        // 在 ParseInstructionsCommand)。
        {SlashCommand::Instructions, "instructions", "slash.desc.instructions", true},
        {SlashCommand::Language, "language", "slash.desc.language", true},
        // /lang 是 /language 的省事别名,跟 LUBANCODE_LANG 环境变量对得上口。
        {SlashCommand::Language, "lang", nullptr, false},
        {SlashCommand::Image, "image", "slash.desc.image", true},
        {SlashCommand::Clear, "clear", "slash.desc.clear", true},
        {SlashCommand::Exit, "exit", "slash.desc.exit", true},
        // /quit 是 /exit 的别名,帮助里不单列(slash.desc.exit 已说明)。
        {SlashCommand::Exit, "quit", nullptr, false},
        {SlashCommand::Context, "context", "slash.desc.context", true},
        // ContextWindow 交互面板单:裸敲开面板,同屏调当前模型的窗口预算
        // 与思考强度;与 /context(占用分析/一行式改窗口)并存,不取代它。
        {SlashCommand::ContextWindow, "context-window", "slash.desc.context_window", true},
        // /usage 只认词,二级参数(session/--by/--json)在 ParseUsageCommand
        // (app/commands/usage_commands)拆。
        {SlashCommand::Usage, "usage", "slash.desc.usage", true},
        // /insights 只认词,二级参数(--since/--sessions/--all-workspaces/
        // status/clean)在 ParseInsightsCommand(app/commands/insights_commands)拆。
        {SlashCommand::Insights, "insights", "slash.desc.insights", true},
        {SlashCommand::Compact, "compact", "slash.desc.compact", true},
        {SlashCommand::Think, "think", "slash.desc.think", true},
        // M10:/effort 与 /think 同一个命令枚举值,解析层面等价;带档位参数
        // 时行为一致,裸敲由 HandleSlashThink 按 raw_word 分流(/effort 给
        // 档位选择面板/概览,/think 保持原文字清单)。帮助面单列一条。
        {SlashCommand::Think, "effort", "slash.desc.effort", false},
        {SlashCommand::Skills, "skills", "slash.desc.skills", true},
        {SlashCommand::Skill, "skill", "slash.desc.skill", true},
        {SlashCommand::Mcp, "mcp", "slash.desc.mcp", true},
        {SlashCommand::Lsp, "lsp", "slash.desc.lsp", true},
        {SlashCommand::Todos, "todos", "slash.desc.todos", true},
        {SlashCommand::Plugins, "plugins", "slash.desc.plugins", true},
        {SlashCommand::Plugin, "plugin", "slash.desc.plugin", true},
        // 自定义 Agent 单阶段 1:/agents 只列 Agent Catalog(只读);
        // /agent 的子命令(doctor/...)在 app/commands/agent_commands 拆。
        {SlashCommand::Agents, "agents", "slash.desc.agents", true},
        {SlashCommand::Agent, "agent", "slash.desc.agent", true},
        {SlashCommand::Tools, "tools", "slash.desc.tools", true},
        // /hooks:hooks 来源/命令/信任/禁用/最近结果与运行记录。分派面早有
        // 处理器,展示面曾整表漏收(HC-05 病灶)——本行翻进帮助与补全。
        {SlashCommand::Hooks, "hooks", "slash.desc.hooks", true},
        {SlashCommand::Memory, "memory", "slash.desc.memory", true},
        {SlashCommand::Sessions, "sessions", "slash.desc.sessions", true},
        {SlashCommand::Resume, "resume", "slash.desc.resume", true},
        {SlashCommand::Archive, "archive", "slash.desc.archive", true},
        {SlashCommand::Delete, "delete", "slash.desc.delete", true},
        {SlashCommand::Export, "export", "slash.desc.export", true},
        {SlashCommand::Copy, "copy", "slash.desc.copy", true},
        {SlashCommand::Title, "title", "slash.desc.title", true},
        {SlashCommand::Soul, "soul", "slash.desc.soul", true},
        {SlashCommand::Prompt, "prompt", "slash.desc.prompt", true},
        {SlashCommand::Background, "background", "slash.desc.background", true},
        // /bg 是省事别名,跟 /background 同义。
        {SlashCommand::Background, "bg", nullptr, false},
        {SlashCommand::Record, "record", "slash.desc.record", true},
        {SlashCommand::Peers, "peers", "slash.desc.peers", true},
        {SlashCommand::Send, "send", "slash.desc.send", true},
        {SlashCommand::Peerperm, "peerperm", "slash.desc.peerperm", true},
        {SlashCommand::Doctor, "doctor", "slash.desc.doctor", true},
        {SlashCommand::Keymap, "keymap", "slash.desc.keymap", true},
        // /trace:工具逐枚追踪账(逐枚追踪单)。分派面有处理器,展示面暂缺
        // (与 /hooks 同类的帮助面旧缺口;它的展示修复不在本单)。
        {SlashCommand::Trace, "trace", nullptr, true},
        // Workflows 自然语言编排单:/workflow 是正门(list/show/graph/
        // validate/run/...),子命令解析在 workflow 层。
        {SlashCommand::Workflow, "workflow", "slash.desc.workflow", true},
        // 持久目标单:objective/status/edit/pause/resume/clear 的二级解析
        // 在 ParseGoalCommand。
        {SlashCommand::Goal, "goal", "slash.desc.goal", true},
        // loop 单:[interval] [prompt] 与 list/status/pause/resume/stop/run
        // 的二级解析在 ParseLoopCommand。
        {SlashCommand::Loop, "loop", "slash.desc.loop", true},
        // Plan 模式单:裸敲/status/off/review/带正文。
        {SlashCommand::Plan, "plan", "slash.desc.plan", true},
        // Persistent/Btw/Fork 会话控制单:持续实施档、旁路无痕问答与时间线分叉。
        {SlashCommand::Persistent, "persistent", "slash.desc.persistent", true},
        {SlashCommand::Btw, "btw", "slash.desc.btw", true},
        {SlashCommand::Fork, "fork", "slash.desc.fork", true},
        // 统一 Package 封装单阶段 1:只读面(list/show/doctor,二级解析在
        // ParsePackageCommand)。
        {SlashCommand::Package, "package", "slash.desc.package", true},
        // 自进化闭环阶段 1:只读面(status/list/show,二级解析在
        // ParseEvolveCommand)。
        {SlashCommand::Evolve, "evolve", "slash.desc.evolve", true},
        // 多渠道消息接入单阶段 2:/channels 只读列渠道账号(配置 × 运行态);
        // /channel 的子命令(show/doctor/start/stop/restart)在
        // app/commands/channel_commands 拆。
        {SlashCommand::Channels, "channels", "slash.desc.channels", true},
        {SlashCommand::Channel, "channel", "slash.desc.channel", true},
        // 端云协同可观测单 T1:只读状态面(裸敲 = status)。
        {SlashCommand::Telemetry, "telemetry", "slash.desc.telemetry", true},
    };
    return table;
}

const SlashCommandDescriptor* FindSlashCommandDescriptor(SlashCommand command) {
    for (const SlashCommandDescriptor& descriptor : SlashCommandDescriptors()) {
        if (descriptor.command == command && descriptor.primary) {
            return &descriptor;
        }
    }
    return nullptr;  // Unknown/NotSlash 不在词汇表上
}

std::vector<std::string> AllSlashReservedWords() {
    std::vector<std::string> words;
    words.reserve(SlashCommandDescriptors().size());
    for (const SlashCommandDescriptor& descriptor : SlashCommandDescriptors()) {
        words.push_back("/" + std::string(descriptor.word));
    }
    return words;
}

const std::vector<SlashCommandInfo>& AllSlashCommands() {
    // 从词汇表现折:desc_key 非空的行才进帮助/补全,表序即展示序。i18n:
    // 说明文字按当前语言现查(tr),语言切换后惰性重建——静态缓存 + 记住
    // "上次是按哪种语言建的",不一致就重来一遍。交互循环是单线程消费
    // (Tab 补全、/help),不用加锁。
    static std::vector<SlashCommandInfo> commands;
    static std::string built_for;
    if (commands.empty() || built_for != CurrentLanguage()) {
        built_for = CurrentLanguage();
        commands.clear();
        commands.reserve(SlashCommandDescriptors().size());
        for (const SlashCommandDescriptor& descriptor : SlashCommandDescriptors()) {
            if (descriptor.desc_key == nullptr) {
                continue;
            }
            commands.push_back({"/" + std::string(descriptor.word), tr(descriptor.desc_key)});
        }
    }
    return commands;
}

namespace {

// 二级词汇表本体:一行一个子命令词。词表逐一核对对应 Parse*Command 函数
// 得出(不是凭 SlashCommand 枚举旁的注释猜的)——provider 复用已有的
// ProviderSubcommands() 顺序,其余照各自 Parse*Command 里字面量比较的顺序
// 誊录。desc_key 走 slash.sub.<command>.<word> 一族(i18n.cpp 里补,中英文
// 都有,不靠 tr() 的 zh-CN 回退撑门面)。
struct SlashSubcommandDescriptor {
    const char* command;   // 一级命令词,带 '/'
    const char* word;      // 子命令词,不带 '/'
    const char* desc_key;  // i18n 键
};

const std::vector<SlashSubcommandDescriptor>& SlashSubcommandDescriptors() {
    static const std::vector<SlashSubcommandDescriptor> table = {
        // /provider:词序同 ProviderSubcommands()。
        {"/provider", "list", "slash.sub.provider.list"},
        {"/provider", "refresh", "slash.sub.provider.refresh"},
        {"/provider", "add", "slash.sub.provider.add"},
        {"/provider", "switch", "slash.sub.provider.switch"},
        {"/provider", "remove", "slash.sub.provider.remove"},
        {"/provider", "set", "slash.sub.provider.set"},
        {"/provider", "edit", "slash.sub.provider.edit"},
        {"/provider", "test", "slash.sub.provider.test"},

        // /instructions:ParseInstructionsCommand 只认 path/reload。
        {"/instructions", "path", "slash.sub.instructions.path"},
        {"/instructions", "reload", "slash.sub.instructions.reload"},

        // /goal:ParseGoalCommand 里字面量比较的顺序(objective 是正文,不是
        // 词,不进补全表)。
        {"/goal", "status", "slash.sub.goal.status"},
        {"/goal", "pause", "slash.sub.goal.pause"},
        {"/goal", "resume", "slash.sub.goal.resume"},
        {"/goal", "clear", "slash.sub.goal.clear"},
        {"/goal", "edit", "slash.sub.goal.edit"},

        // /loop:ParseLoopCommand 的六个子命令词。
        {"/loop", "list", "slash.sub.loop.list"},
        {"/loop", "status", "slash.sub.loop.status"},
        {"/loop", "pause", "slash.sub.loop.pause"},
        {"/loop", "resume", "slash.sub.loop.resume"},
        {"/loop", "stop", "slash.sub.loop.stop"},
        {"/loop", "run", "slash.sub.loop.run"},

        // /plan:ParsePlanCommand 的三个子命令词。
        {"/plan", "status", "slash.sub.plan.status"},
        {"/plan", "off", "slash.sub.plan.off"},
        {"/plan", "review", "slash.sub.plan.review"},

        // /persistent 与 /btw 的二级词。
        {"/persistent", "on", "slash.sub.persistent.on"},
        {"/persistent", "off", "slash.sub.persistent.off"},
        {"/persistent", "status", "slash.sub.persistent.status"},
        {"/btw", "cancel", "slash.sub.btw.cancel"},

        // /record:ParseRecordCommand 的十个子命令词。
        {"/record", "status", "slash.sub.record.status"},
        {"/record", "start", "slash.sub.record.start"},
        {"/record", "note", "slash.sub.record.note"},
        {"/record", "pause", "slash.sub.record.pause"},
        {"/record", "resume", "slash.sub.record.resume"},
        {"/record", "stop", "slash.sub.record.stop"},
        {"/record", "cancel", "slash.sub.record.cancel"},
        {"/record", "list", "slash.sub.record.list"},
        {"/record", "install", "slash.sub.record.install"},
        {"/record", "discard", "slash.sub.record.discard"},
    };
    return table;
}

}  // namespace

const std::vector<SlashCommandSubcommands>& AllSlashSubcommandGroups() {
    // AllSlashCommands() 同一套"现折 + 记上次建表用的语言"写法:i18n 说明
    // 文字按当前语言现查,语言切换后惰性重建。表序即 SlashSubcommandDescriptors()
    // 的登记序,组内子命令保持登记顺序。
    static std::vector<SlashCommandSubcommands> groups;
    static std::string built_for;
    if (groups.empty() || built_for != CurrentLanguage()) {
        built_for = CurrentLanguage();
        groups.clear();
        for (const SlashSubcommandDescriptor& descriptor : SlashSubcommandDescriptors()) {
            auto it = std::find_if(groups.begin(), groups.end(), [&](const SlashCommandSubcommands& g) {
                return g.command == descriptor.command;
            });
            if (it == groups.end()) {
                groups.push_back({descriptor.command, {}});
                it = groups.end() - 1;
            }
            it->entries.push_back({descriptor.word, tr(descriptor.desc_key)});
        }
    }
    return groups;
}

std::vector<std::string> FormatSlashCommandListLines() {
    // 帮助清单的唯一排版口(P3-2):--help 的斜杠命令节与 /help 的正文都打
    // 这里出的行,与 Tab 补全同一份 AllSlashCommands,名单不许各列各的。
    const std::vector<SlashCommandInfo>& commands = AllSlashCommands();
    std::size_t name_width = 0;
    for (const SlashCommandInfo& command : commands) {
        name_width = name_width > command.name.size() ? name_width : command.name.size();
    }
    std::vector<std::string> lines;
    lines.reserve(commands.size());
    for (const SlashCommandInfo& command : commands) {
        std::string line = "  ";
        line += command.name;
        line.append(name_width - command.name.size() + 2, ' ');
        line += command.description;
        lines.push_back(std::move(line));
    }
    return lines;
}

}  // namespace lubancode::cli
