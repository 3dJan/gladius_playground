#pragma once

#include "nodes/InstrumentedCpuVisitor.h"

#include <array>
#include <cstdint>
#include <future>
#include <memory>
#include <optional>
#include <string>

namespace gladius
{
    class Document;
}

namespace gladius::ui
{
    class SurfaceProbe
    {
      public:
        [[nodiscard]] std::shared_ptr<nodes::CpuSurfaceTrace const>
        render(std::shared_ptr<Document> const & document,
               std::shared_ptr<nodes::CpuSurfaceTrace const> const & pinned);
        void reset();

      private:
        struct Request
        {
            std::array<float, 3> point{};
            std::uint64_t documentIdentity{};
            std::uint64_t documentVersion{};
            std::uint64_t previewRevision{};

            bool operator==(Request const &) const = default;
        };

        struct Result
        {
            Request request;
            std::shared_ptr<nodes::CpuSurfaceTrace const> trace;
            std::string error;
        };

        std::array<float, 3> m_point{};
        bool m_requested{};
        std::optional<Result> m_result;
        std::future<Result> m_work;
    };
}
