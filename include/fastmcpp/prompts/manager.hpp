#pragma once
#include "fastmcpp/exceptions.hpp"
#include "fastmcpp/prompts/prompt.hpp"
#include "fastmcpp/util/component_index.hpp"

#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace fastmcpp::prompts
{

class PromptManager
{
    using Pin = util::versions::Pin;

  public:
    void add(const std::string& name, const Prompt& p)
    {
        Prompt stored = p;
        stored.name = name;
        register_prompt(stored);
    }

    void register_prompt(const Prompt& p)
    {
        prompts_.put(p.name, p);
    }

    const Prompt* exact(const std::string& name, const Pin& version) const
    {
        return prompts_.exact(name, version);
    }
    const Prompt* find(const std::string& name, const Pin& pin = {},
                       const std::function<bool(const Prompt&)>& allowed = {}) const
    {
        return prompts_.find(name, pin, allowed);
    }
    const Prompt& get(const std::string& name, const Pin& pin = {}) const
    {
        if (auto prompt = find(name, pin))
            return *prompt;
        throw NotFoundError("Prompt not found: " + name);
    }
    bool has(const std::string& name, const Pin& pin = {}) const
    {
        return find(name, pin) != nullptr;
    }
    void remove_prompt(const std::string& name, const Pin& version = {})
    {
        prompts_.remove(name, version);
    }
    std::vector<Prompt> list() const
    {
        return prompts_.list();
    }
    std::vector<std::string> list_names() const
    {
        return prompts_.names();
    }

    std::vector<PromptMessage> render(const std::string& name, const Json& args = Json::object(),
                                      const Pin& pin = {}) const
    {
        const auto& prompt = get(name, pin);
        if (prompt.generator)
            return prompt.generator(args);
        // Legacy: use template rendering
        return {PromptMessage{"user", prompt.template_string()}};
    }

  private:
    util::versions::ComponentIndex<Prompt> prompts_;
};

} // namespace fastmcpp::prompts
