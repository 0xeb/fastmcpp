#include "fastmcpp/providers/transforms/search/jev_search.hpp"

#include "fastmcpp/client/auth.hpp"
#include "fastmcpp/exceptions.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <future>
#include <random>
#include <stdexcept>
#include <thread>

namespace fastmcpp::providers::transforms::search
{

namespace
{

const char* const kWideInstructions =
    "Which of these tools is the right one to call to carry out the user's request in "
    "`request`? Each option is a tool name; its description summarizes what the tool does.";
const char* const kRerankInstructions =
    "Exactly one of these tools is the right one to call for the user's request in `request`. "
    "Which one? Read what each tool actually does and what parameters it takes, not just its "
    "name.";
const char* const kApiKeyEnv = "TYPESAFE_API_KEY";
const char* const kBaseUrlEnv = "TYPESAFE_BASE_URL";
const char* const kEllipsis = "\xE2\x80\xA6";

std::optional<std::string> env(const char* name)
{
#ifdef _MSC_VER
    char* value = nullptr;
    std::size_t size = 0;
    if (_dupenv_s(&value, &size, name) != 0 || !value)
        return std::nullopt;
    std::string out(value);
    std::free(value);
#else
    const char* value = std::getenv(name);
    if (!value)
        return std::nullopt;
    std::string out(value);
#endif
    if (out.empty())
        return std::nullopt;
    return out;
}

std::string strip(const std::string& text)
{
    const auto begin = text.find_first_not_of(" \t\r\n\f\v");
    if (begin == std::string::npos)
        return "";
    const auto end = text.find_last_not_of(" \t\r\n\f\v");
    return text.substr(begin, end - begin + 1);
}

std::string rstrip(const std::string& text)
{
    const auto end = text.find_last_not_of(" \t\r\n\f\v");
    return end == std::string::npos ? "" : text.substr(0, end + 1);
}

/// Byte offsets of each code point in @p text.
std::vector<std::size_t> code_points(const std::string& text)
{
    std::vector<std::size_t> starts;
    for (std::size_t i = 0; i < text.size(); ++i)
        if ((static_cast<unsigned char>(text[i]) & 0xC0) != 0x80)
            starts.push_back(i);
    return starts;
}

/// @p text cut to @p limit code points, ending in an ellipsis when cut.
std::string clip(const std::string& text, int limit)
{
    const auto starts = code_points(text);
    if (static_cast<int>(starts.size()) <= limit)
        return text;
    const std::string head = text.substr(0, starts[static_cast<std::size_t>(limit - 1)]);
    return rstrip(head) + kEllipsis;
}

std::string fit_id(const std::string& name)
{
    return "fits::" + name;
}

Json fit_question(const std::string& name)
{
    return Json{{"type", "noul"},
                {"instructions", "Does the tool described at `tools." + name +
                                     "` do the specific thing the user's request in `request` "
                                     "asks for?"}};
}

double probability(const SystemOneAnswer& answer, const std::string& name)
{
    auto it = answer.probabilities.find(name);
    return it == answer.probabilities.end() ? 0.0 : it->second;
}

const SystemOneAnswer& answer_of(const std::map<std::string, SystemOneAnswer>& answers,
                                 const std::string& key)
{
    auto it = answers.find(key);
    if (it == answers.end())
        throw std::runtime_error("System One response has no answer for '" + key + "'");
    return it->second;
}

/// Run @p work over every chunk concurrently, keeping chunk order.
template <typename T, typename F>
std::vector<T> gather(const std::vector<std::vector<std::string>>& chunks, F work)
{
    std::vector<std::future<T>> pending;
    pending.reserve(chunks.size());
    for (const auto& chunk : chunks)
        pending.push_back(std::async(std::launch::async, [&work, chunk] { return work(chunk); }));
    std::vector<T> out;
    std::exception_ptr failure;
    for (auto& f : pending)
    {
        try
        {
            out.push_back(f.get());
        }
        catch (...)
        {
            if (!failure)
                failure = std::current_exception();
        }
    }
    if (failure)
        std::rethrow_exception(failure);
    return out;
}

class TypeSafeClient : public SystemOneClient
{
    static constexpr int kMaxRetries = 2;

    static bool retryable_status(int status)
    {
        return status == 408 || status == 429 || (status >= 500 && status < 600);
    }

    /// Delay before retry @p attempt (1-based): 0.5 s doubling to 5 s, less up to 25% jitter.
    static double backoff_seconds(int attempt)
    {
        const double exponential = std::min(5.0, 0.5 * std::ldexp(1.0, attempt - 1));
        static thread_local std::mt19937 rng{std::random_device{}()};
        std::uniform_real_distribution<double> jitter(0.0, 0.25);
        return exponential * (1.0 - jitter(rng));
    }

    static std::optional<double> retry_after_seconds(const client::HttpResponse& response)
    {
        for (const auto& [header, scale] :
             {std::pair<const char*, double>{"retry-after-ms", 0.001}, {"retry-after", 1.0}})
        {
            for (const auto& [name, value] : response.headers)
            {
                std::string lower = name;
                std::transform(lower.begin(), lower.end(), lower.begin(),
                               [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                if (lower != header)
                    continue;
                try
                {
                    std::size_t used = 0;
                    const double parsed = std::stod(value, &used);
                    if (std::isfinite(parsed) && parsed >= 0)
                        return parsed * scale;
                }
                catch (const std::exception&)
                {
                }
            }
        }
        return std::nullopt;
    }

  public:
    TypeSafeClient(std::string api_key, std::string model, std::chrono::milliseconds timeout,
                   std::string base_url)
        : api_key_(std::move(api_key)), model_(std::move(model)), base_url_(std::move(base_url)),
          http_(client::auth::default_http_function(
              true, std::chrono::seconds(std::max<long long>(
                        1, std::chrono::duration_cast<std::chrono::seconds>(timeout).count()))))
    {
        while (!base_url_.empty() && base_url_.back() == '/')
            base_url_.pop_back();
    }

    std::map<std::string, SystemOneAnswer> system_one(const Json& state,
                                                      const Json& questions) override
    {
        client::auth::HttpRequest request;
        request.method = "POST";
        request.url = base_url_ + "/v1/systemone";
        request.headers = {{"Authorization", "Bearer " + api_key_},
                           {"Content-Type", "application/json"},
                           {"Accept", "application/json"}};
        request.body = Json{{"state", state}, {"model", model_}, {"questions", questions}}.dump();
        client::HttpResponse response;
        for (int attempt = 0;; ++attempt)
        {
            if (attempt > 0)
                request.headers["X-TypeSafe-Retry-Count"] = std::to_string(attempt);
            std::optional<double> retry_after;
            response = {};
            try
            {
                response = http_(request);
                if (response.status >= 200 && response.status < 300)
                    break;
                if (attempt >= kMaxRetries || !retryable_status(response.status))
                    throw TransportError("TypeSafe System One request failed with HTTP " +
                                         std::to_string(response.status) + ": " +
                                         response.body.substr(0, 200));
                retry_after = retry_after_seconds(response);
            }
            catch (const TransportError&)
            {
                if (attempt >= kMaxRetries ||
                    (response.status != 0 && !retryable_status(response.status)))
                    throw;
                response = {};
            }
            std::this_thread::sleep_for(
                std::chrono::duration<double>(retry_after.value_or(backoff_seconds(attempt + 1))));
        }
        const Json body = Json::parse(response.body);
        const Json raw_answers = body.value("answers", Json::object());
        std::map<std::string, SystemOneAnswer> answers;
        for (const auto& [name, raw] : raw_answers.items())
        {
            SystemOneAnswer answer;
            answer.type = raw.value("type", std::string());
            if (raw.contains("probabilities") && raw["probabilities"].is_object())
                for (const auto& [option, p] : raw["probabilities"].items())
                    if (p.is_number())
                        answer.probabilities[option] = p.get<double>();
            if (raw.contains("noul") && raw["noul"].is_number())
                answer.noul = raw["noul"].get<double>();
            answers.emplace(name, std::move(answer));
        }
        return answers;
    }

  private:
    std::string api_key_;
    std::string model_;
    std::string base_url_;
    client::auth::HttpFunction http_;
};

} // namespace

std::shared_ptr<SystemOneClient> make_typesafe_client(std::string api_key, std::string model,
                                                      std::chrono::milliseconds timeout,
                                                      std::optional<std::string> base_url)
{
    if (!base_url)
        base_url = env(kBaseUrlEnv);
    return std::make_shared<TypeSafeClient>(std::move(api_key), std::move(model), timeout,
                                            base_url.value_or("https://api.typesafe.ai"));
}

JevSearchTransform::JevSearchTransform(JevOptions jev, Options options)
    : BaseSearchTransform(std::move(options)), jev_(std::move(jev))
{
    if (jev_.shortlist < 1)
        throw std::invalid_argument("shortlist must be at least 1");
    if (jev_.chunk_size < 1 || jev_.chunk_size > kMaxChoiceOptions)
        throw std::invalid_argument("chunk_size must be between 1 and " +
                                    std::to_string(kMaxChoiceOptions));
    if (jev_.close_read && jev_.shortlist * 2 > jev_.chunk_size)
        throw std::invalid_argument(
            "shortlist must be at most half of chunk_size when close_read is enabled");
    if (jev_.fit_threshold < 0 || jev_.fit_threshold > 1)
        throw std::invalid_argument("fit_threshold must be between 0 and 1");
    if (jev_.summary_chars < 8 || jev_.detail_chars < 8)
        throw std::invalid_argument("summary_chars and detail_chars must be at least 8");
    if (!jev_.client)
    {
        if (!jev_.api_key || jev_.api_key->empty())
            jev_.api_key = env(kApiKeyEnv);
        if (!jev_.api_key)
            throw std::invalid_argument(
                std::string("JevSearchTransform needs a TypeSafe API key: pass api_key or set ") +
                kApiKeyEnv);
    }
    client_ = jev_.client;
    max_candidates_ = std::min(3 * jev_.shortlist, kMaxChoiceOptions);
}

BaseSearchTransform::SearchToolSpec JevSearchTransform::search_tool_spec() const
{
    return {"query", "What you need to do, in natural language; not keywords",
            "Find the tools that carry out a request.\n\nReturns the best-fitting tool "
            "definitions, best first, in the\nsame format as list_tools. Returns nothing when no "
            "tool fits."};
}

std::shared_ptr<SystemOneClient> JevSearchTransform::client() const
{
    std::lock_guard<std::mutex> lock(mutex_);
    if (!client_)
        client_ = make_typesafe_client(*jev_.api_key, jev_.model, jev_.timeout);
    return client_;
}

std::string JevSearchTransform::summary(const tools::Tool& tool, int limit)
{
    const std::string text = strip(tool.description().value_or(""));
    std::string first = strip(text.substr(0, text.find("\n\n")));
    if (first.empty())
    {
        first = tool.name();
        std::replace(first.begin(), first.end(), '_', ' ');
    }
    return clip(first, limit);
}

std::string JevSearchTransform::detail(const tools::Tool& tool, int limit)
{
    return clip(serialize_tools_for_output_markdown({tool}), limit);
}

std::pair<std::map<std::string, std::string>, std::map<std::string, std::string>>
JevSearchTransform::render(const std::vector<tools::Tool>& tools) const
{
    std::map<std::string, std::string> summaries, details;
    for (const auto& tool : tools)
    {
        const std::string key = Json::array({tool.name(), tool.description().value_or(""),
                                             tool.input_schema(), tool.output_schema()})
                                    .dump();
        std::pair<std::string, std::string> text;
        {
            std::lock_guard<std::mutex> lock(mutex_);
            auto it = texts_.find(key);
            if (it != texts_.end())
                text = it->second;
            else
            {
                text = {summary(tool, jev_.summary_chars), detail(tool, jev_.detail_chars)};
                texts_.emplace(key, text);
            }
        }
        summaries[tool.name()] = text.first;
        details[tool.name()] = text.second;
    }
    return {summaries, details};
}

std::vector<std::vector<std::string>>
JevSearchTransform::chunks(const std::vector<std::string>& names) const
{
    std::vector<std::vector<std::string>> out;
    for (std::size_t i = 0; i < names.size(); i += static_cast<std::size_t>(jev_.chunk_size))
        out.emplace_back(names.begin() + static_cast<std::ptrdiff_t>(i),
                         names.begin() + static_cast<std::ptrdiff_t>(
                                             std::min(names.size(), i + jev_.chunk_size)));
    return out;
}

std::vector<std::string>
JevSearchTransform::rank_chunk(const std::string& query, const std::vector<std::string>& names,
                               const std::map<std::string, std::string>& summaries) const
{
    Json criteria = Json::object();
    for (const auto& name : names)
        criteria[name] = summaries.at(name);
    auto answers = client()->system_one(
        Json{{"request", query}},
        Json{{"which",
              {{"type", "choice"}, {"instructions", kWideInstructions}, {"criteria", criteria}}}});
    const auto& which = answer_of(answers, "which");
    std::vector<std::string> ranked = names;
    std::stable_sort(ranked.begin(), ranked.end(), [&](const std::string& a, const std::string& b)
                     { return probability(which, a) > probability(which, b); });
    if (static_cast<int>(ranked.size()) > jev_.shortlist)
        ranked.resize(static_cast<std::size_t>(jev_.shortlist));
    return ranked;
}

std::vector<std::pair<std::string, double>>
JevSearchTransform::rank_and_fit_chunk(const std::string& query,
                                       const std::vector<std::string>& names,
                                       const std::map<std::string, std::string>& summaries) const
{
    Json criteria = Json::object();
    for (const auto& name : names)
        criteria[name] = summaries.at(name);
    Json questions = {
        {"which",
         {{"type", "choice"}, {"instructions", kWideInstructions}, {"criteria", criteria}}}};
    for (const auto& name : names)
        questions[fit_id(name)] = fit_question(name);
    auto answers = client()->system_one(Json{{"request", query}, {"tools", criteria}}, questions);
    const auto& which = answer_of(answers, "which");
    std::vector<std::pair<std::string, double>> out;
    for (const auto& name : names)
        if (answer_of(answers, fit_id(name)).noul >= jev_.fit_threshold)
            out.emplace_back(name, probability(which, name));
    return out;
}

std::vector<std::string>
JevSearchTransform::single_pass(const std::string& query, const std::vector<std::string>& names,
                                const std::map<std::string, std::string>& summaries) const
{
    auto results = gather<std::vector<std::pair<std::string, double>>>(
        chunks(names), [&](const std::vector<std::string>& chunk)
        { return rank_and_fit_chunk(query, chunk, summaries); });
    std::vector<std::pair<std::string, double>> fitting;
    for (auto& result : results)
        fitting.insert(fitting.end(), result.begin(), result.end());
    std::stable_sort(fitting.begin(), fitting.end(),
                     [](const auto& a, const auto& b) { return a.second > b.second; });
    std::vector<std::string> out;
    for (auto& [name, _] : fitting)
        out.push_back(name);
    return out;
}

std::vector<std::string>
JevSearchTransform::narrow(const std::string& query, std::vector<std::string> names,
                           const std::map<std::string, std::string>& summaries) const
{
    while (static_cast<int>(names.size()) > max_candidates_)
    {
        auto ranked = gather<std::vector<std::string>>(
            chunks(names), [&](const std::vector<std::string>& chunk)
            { return rank_chunk(query, chunk, summaries); });
        names.clear();
        for (auto& chunk : ranked)
            names.insert(names.end(), chunk.begin(), chunk.end());
    }
    return names;
}

std::vector<std::string>
JevSearchTransform::rerank(const std::string& query, const std::vector<std::string>& names,
                           const std::map<std::string, std::string>& summaries,
                           const std::map<std::string, std::string>& details) const
{
    Json criteria = Json::object();
    Json tools = Json::object();
    for (const auto& name : names)
    {
        criteria[name] = details.at(name);
        tools[name] = summaries.at(name);
    }
    Json questions = {
        {"which",
         {{"type", "choice"}, {"instructions", kRerankInstructions}, {"criteria", criteria}}}};
    for (const auto& name : names)
        questions[fit_id(name)] = fit_question(name);
    auto answers = client()->system_one(Json{{"request", query}, {"tools", tools}}, questions);
    const auto& which = answer_of(answers, "which");
    std::vector<std::string> fitting;
    for (const auto& name : names)
        if (answer_of(answers, fit_id(name)).noul >= jev_.fit_threshold)
            fitting.push_back(name);
    std::stable_sort(fitting.begin(), fitting.end(), [&](const std::string& a, const std::string& b)
                     { return probability(which, a) > probability(which, b); });
    return fitting;
}

std::vector<tools::Tool> JevSearchTransform::do_search(const std::vector<tools::Tool>& tools,
                                                       const std::string& query) const
{
    if (tools.empty() || strip(query).empty())
        return {};
    auto [summaries, details] = render(tools);
    std::vector<std::string> names;
    std::map<std::string, const tools::Tool*> by_name;
    for (const auto& tool : tools)
    {
        if (!by_name.count(tool.name()))
            names.push_back(tool.name());
        by_name[tool.name()] = &tool;
    }
    std::vector<std::string> fitting;
    if (jev_.close_read)
        fitting = rerank(query, narrow(query, names, summaries), summaries, details);
    else
        fitting = single_pass(query, names, summaries);
    std::vector<tools::Tool> out;
    for (const auto& name : fitting)
    {
        if (static_cast<int>(out.size()) >= max_results())
            break;
        out.push_back(*by_name.at(name));
    }
    return out;
}

} // namespace fastmcpp::providers::transforms::search
