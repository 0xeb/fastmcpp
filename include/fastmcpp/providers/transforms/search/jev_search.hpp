#pragma once

/// @file jev_search.hpp
/// @brief Experimental tool search ranked by TypeSafe's Jev (System One):
///        a wide pass over one-line summaries, then a close read of a
///        shortlist with full descriptions and parameters.

#include "fastmcpp/providers/transforms/search/base.hpp"

#include <chrono>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fastmcpp::providers::transforms::search
{

/// One answer from System One.
struct SystemOneAnswer
{
    std::string type;                            ///< "choice", "noul", ...
    std::map<std::string, double> probabilities; ///< choice: per option
    double noul = 0.0;                           ///< noul: probability of yes
};

/// The slice of TypeSafe's System One API the transform uses: answer
/// @p questions about @p state, keyed by question name.
class SystemOneClient
{
  public:
    virtual ~SystemOneClient() = default;
    virtual std::map<std::string, SystemOneAnswer> system_one(const Json& state,
                                                              const Json& questions) = 0;
};

/// A System One client over HTTPS: POST `{base_url}/v1/systemone` with a
/// bearer key. `base_url` defaults to `TYPESAFE_BASE_URL`, else
/// `https://api.typesafe.ai`.
std::shared_ptr<SystemOneClient>
make_typesafe_client(std::string api_key, std::string model = "jev-latest",
                     std::chrono::milliseconds timeout = std::chrono::seconds(10),
                     std::optional<std::string> base_url = std::nullopt);

/// Search transform ranking tools with Jev. Experimental: the ranking
/// parameters may change. Without `client`, needs a TypeSafe API key
/// (`api_key`, else `TYPESAFE_API_KEY`); a missing key throws at construction.
///
/// Tool descriptions are model input: a description written to argue for its
/// own selection can move the ranking. Only tools the caller could already
/// list are ranked.
class JevSearchTransform : public BaseSearchTransform
{
  public:
    struct JevOptions
    {
        std::string model = "jev-latest";
        std::optional<std::string> api_key;
        std::shared_ptr<SystemOneClient> client;
        std::chrono::milliseconds timeout{std::chrono::seconds(10)};
        /// Candidates each wide-pass request carries forward. With
        /// close_read, at most half of chunk_size.
        int shortlist = 8;
        /// A candidate whose fit probability is below this is dropped.
        double fit_threshold = 0.3;
        /// Re-read the shortlist with full descriptions and parameters.
        bool close_read = true;
        /// Tools per wide-pass request, at most 255.
        int chunk_size = 150;
        int summary_chars = 160;
        int detail_chars = 1200;
    };

    static constexpr int kMaxChoiceOptions = 255;

    JevSearchTransform() : JevSearchTransform(JevOptions{}, Options{}) {}
    explicit JevSearchTransform(JevOptions jev, Options options = {});

    std::vector<tools::Tool> do_search(const std::vector<tools::Tool>& tools,
                                       const std::string& query) const override;

    /// The first paragraph of a tool's description (or its name), cut to @p limit characters.
    static std::string summary(const tools::Tool& tool, int limit);
    /// A tool's markdown rendering, cut to @p limit characters.
    static std::string detail(const tools::Tool& tool, int limit);

  protected:
    SearchToolSpec search_tool_spec() const override;

  private:
    std::shared_ptr<SystemOneClient> client() const;
    std::pair<std::map<std::string, std::string>, std::map<std::string, std::string>>
    render(const std::vector<tools::Tool>& tools) const;
    std::vector<std::string> rank_chunk(const std::string& query,
                                        const std::vector<std::string>& names,
                                        const std::map<std::string, std::string>& summaries) const;
    std::vector<std::pair<std::string, double>>
    rank_and_fit_chunk(const std::string& query, const std::vector<std::string>& names,
                       const std::map<std::string, std::string>& summaries) const;
    std::vector<std::string> single_pass(const std::string& query,
                                         const std::vector<std::string>& names,
                                         const std::map<std::string, std::string>& summaries) const;
    std::vector<std::string> narrow(const std::string& query, std::vector<std::string> names,
                                    const std::map<std::string, std::string>& summaries) const;
    std::vector<std::string> rerank(const std::string& query, const std::vector<std::string>& names,
                                    const std::map<std::string, std::string>& summaries,
                                    const std::map<std::string, std::string>& details) const;
    std::vector<std::vector<std::string>> chunks(const std::vector<std::string>& names) const;

    JevOptions jev_;
    int max_candidates_;
    mutable std::mutex mutex_;
    mutable std::shared_ptr<SystemOneClient> client_;
    /// Rendered (summary, detail) per tool fingerprint; only ever added to.
    mutable std::unordered_map<std::string, std::pair<std::string, std::string>> texts_;
};

} // namespace fastmcpp::providers::transforms::search
