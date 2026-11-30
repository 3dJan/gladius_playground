#pragma once

#include "../tools/ITool.h"
#include "../tools/ToolRegistry.h"

#include <coro/coro.hpp>
#include <functional>
#include <nlohmann/json.hpp>
#include <utility>

namespace gladius::design
{
    /// @brief Lightweight adapter wrapping a coroutine function as an ITool, so tool bodies
    ///        that need to await GPU or network work stay written as lambdas.
    class CoroutineFunctionTool final : public tools::ITool
    {
      public:
        using Callback = std::function<coro::task<nlohmann::json>(nlohmann::json const &)>;

        CoroutineFunctionTool(tools::ToolDefinition definition, Callback callback)
            : m_definition(std::move(definition))
            , m_callback(std::move(callback))
        {
        }

        [[nodiscard]] tools::ToolDefinition definition() const override
        {
            return m_definition;
        }

        [[nodiscard]] coro::task<nlohmann::json>
        execute(nlohmann::json const & arguments, io::CancellationToken const & cancellation) override
        {
            if (cancellation.isCancelled())
            {
                co_return nlohmann::json{{"success", false}, {"error", "Tool execution cancelled"}};
            }
            if (!m_callback)
            {
                co_return nlohmann::json{{"success", false}, {"error", "Tool has no callback"}};
            }
            co_return co_await m_callback(arguments);
        }

      private:
        tools::ToolDefinition m_definition;
        Callback m_callback;
    };

    /**
     * @brief Convenience registration helper mirroring `Registry::registerSyncTool`.
     */
    inline void registerCoroutineTool(tools::ToolRegistry & registry,
                                      tools::ToolDefinition definition,
                                      std::function<coro::task<nlohmann::json>(nlohmann::json const &)> callback)
    {
        registry.registerTool(std::make_shared<CoroutineFunctionTool>(std::move(definition), std::move(callback)));
    }

} // namespace gladius::design
