#include "ScratchDocument.h"

#include "TemplateSeed.h"
#include "../Document.h"
#include "../ExpressionParser.h"
#include "../ProgramSnippetApplier.h"
#include "../compute/ApplicationComputeRuntime.h"
#include "../io/3mf/ResourceIdUtil.h"
#include "../nodes/Assembly.h"
#include "../nodes/DerivedNodes.h"
#include "../nodes/GraphFlattener.h"
#include "../nodes/Model.h"

#include <atomic>
#include <filesystem>
#include <sstream>
#include <system_error>

namespace gladius::design
{
    namespace
    {
        struct TempFileCleanup
        {
            std::filesystem::path path;
            ~TempFileCleanup()
            {
                if (!path.empty())
                {
                    std::error_code ec;
                    std::filesystem::remove(path, ec);
                }
            }
        };

        std::filesystem::path uniqueScratchPath()
        {
            static std::atomic<std::uint64_t> s_counter{0};
            auto const n = s_counter.fetch_add(1, std::memory_order_relaxed);
            return std::filesystem::temp_directory_path()
                   / ("gladius_scratch_component_" + std::to_string(n) + ".3mf");
        }

        /// @brief Root function of the scratch assembly (the template's `main`), 0 when absent
        nodes::ResourceId findMainFunctionId(nodes::Assembly & assembly)
        {
            nodes::ResourceId mainId = 0;
            for (auto const & [fid, model] : assembly.getFunctions())
            {
                if (!model)
                {
                    continue;
                }
                auto const name = model->getDisplayName().value_or("");
                if (name == "main" || name == "main_3" || fid == 3)
                {
                    mainId = fid;
                    if (name == "main" || name == "main_3")
                    {
                        break;
                    }
                }
            }
            return mainId;
        }
    } // namespace

    ScratchComponentDocument::ScratchComponentDocument(events::SharedLogger logger,
                                                       compute::IBackendRuntime * runtime)
        : m_logger(std::move(logger))
        , m_runtime(runtime)
    {
    }

    ScratchComponentDocument::~ScratchComponentDocument() = default;

    bool ScratchComponentDocument::initialize(std::string & errorOut)
    {
        if (!m_logger)
        {
            m_logger = std::make_shared<events::Logger>(events::OutputMode::Silent);
        }
        m_document = std::make_unique<Document>(m_logger);
        if (m_runtime != nullptr)
        {
            m_document->setBackendRuntime(m_runtime);
        }
        auto const seed = seedVolumetricTemplate(m_document.get());
        if (!seed.success)
        {
            errorOut = seed.error.empty() ? "Failed to seed scratch document" : seed.error;
            return false;
        }
        // The template's build item is translated far from the design origin. A component is
        // authored and verified in the global design frame, so the scratch scene must use that
        // frame too, otherwise every probe at the origin comes back empty.
        if (auto const model = m_document->get3mfModel(); model)
        {
            Lib3MF::sTransform identity;
            io::setTransformToIdentity(identity);
            auto items = model->GetBuildItems();
            while (items->MoveNext())
            {
                if (auto const item = items->GetCurrent(); item)
                {
                    item->SetObjectTransform(identity);
                }
            }
            m_document->updateDocumentFrom3mfModel();
        }
        return true;
    }

    ScratchValidationResult ScratchComponentDocument::validateStandalone(
      std::size_t maxFlatNodes) const
    {
        ScratchValidationResult result;
        if (!m_document)
        {
            result.error = "Scratch document is not initialized";
            return result;
        }

        result.facts = collectRenderabilityFacts(m_document.get(), /*includeBounds=*/m_runtime != nullptr);
        if (!result.facts.isRenderable())
        {
            result.error = result.facts.blockersAsText();
            return result;
        }

        if (m_runtime != nullptr || result.facts.boundsNumeric)
        {
            result.domainGate = checkDomainBounds(result.facts);
            if (!result.domainGate.passed)
            {
                result.error = result.domainGate.message;
                return result;
            }
        }
        else
        {
            result.domainGate = GateResult::pass({{"skipped", "no_backend_runtime"}});
        }

        result.budgetGate = checkFlatNodeBudget(*m_document, maxFlatNodes);
        result.flatNodeCount = result.budgetGate.evidence.value("expectedNodeCount", std::size_t{0});
        if (!result.budgetGate.passed)
        {
            result.error = result.budgetGate.message;
            return result;
        }

        result.passed = true;
        return result;
    }

    bool ScratchComponentDocument::mergeInto(Document & targetDoc,
                                             std::string const & targetFunctionName,
                                             std::string & importedDisplayNameOut,
                                             std::string & errorOut) const
    {
        if (!m_document || !m_document->getAssembly())
        {
            errorOut = "Scratch document has no assembly";
            return false;
        }
        std::string resolvedTarget = targetFunctionName;
        if (resolvedTarget.empty())
        {
            // Prefer the function actually bound to the scratch document's output chain (level
            // set): leaf agents leave the template `main_3` untouched and bind their new component
            // function via `ensure_output_chain`. Fall back to `main_3` only if no level set
            // points to a named function.
            auto const facts = collectRenderabilityFacts(m_document.get());
            if (facts.rootFunctionId != 0)
            {
                if (auto const model = m_document->getAssembly()->findModel(facts.rootFunctionId))
                {
                    resolvedTarget = model->getDisplayName().value_or("");
                }
            }
            if (resolvedTarget.empty())
            {
                if (auto const mainId = findMainFunctionId(*m_document->getAssembly()); mainId != 0)
                {
                    if (auto const model = m_document->getAssembly()->findModel(mainId))
                    {
                        resolvedTarget = model->getDisplayName().value_or("");
                    }
                }
            }
            if (resolvedTarget.empty())
            {
                for (auto const & [fid, model] : m_document->getAssembly()->getFunctions())
                {
                    std::ignore = fid;
                    if (!model)
                    {
                        continue;
                    }
                    if (auto const name = model->getDisplayName().value_or(""); !name.empty())
                    {
                        resolvedTarget = name;
                        break;
                    }
                }
            }
        }
        if (resolvedTarget.empty())
        {
            errorOut = "Scratch document has no named function to merge";
            return false;
        }

        TempFileCleanup cleanup{uniqueScratchPath()};
        auto const scratchModel = m_document->get3mfModel();
        if (scratchModel)
        {
            // Merge in memory, pruning the scratch to the authored function and its dependency
            // closure so the template's function library is never dragged into the target.
            nodes::ResourceId rootFunctionId = 0;
            auto const facts = collectRenderabilityFacts(m_document.get());
            if (facts.rootFunctionId != 0)
            {
                rootFunctionId = facts.rootFunctionId;
            }
            else
            {
                if (auto const mainId = findMainFunctionId(*m_document->getAssembly()); mainId != 0)
                {
                    rootFunctionId = mainId;
                }
            }

            auto const match = targetDoc.mergeAndResolveClosure(scratchModel, cleanup.path, rootFunctionId, resolvedTarget);
            if (match.id == 0)
            {
                errorOut = "mergeAndResolveClosure failed for function '" + resolvedTarget + "'";
                return false;
            }
            importedDisplayNameOut = match.model
                                        ? match.model->getDisplayName().value_or(resolvedTarget) + "_" + std::to_string(match.id)
                                        : resolvedTarget + "_" + std::to_string(match.id);
        }
        else
        {
            m_document->saveAs(cleanup.path, /*writeThumbnail=*/false);
            if (!std::filesystem::exists(cleanup.path))
            {
                errorOut = "Failed to serialize scratch document to " + cleanup.path.string();
                return false;
            }

            auto const match = targetDoc.mergeAndResolve(cleanup.path, resolvedTarget);
            if (match.id == 0)
            {
                errorOut = "mergeAndResolve failed for function '" + resolvedTarget + "'";
                return false;
            }
            importedDisplayNameOut = match.model
                                        ? match.model->getDisplayName().value_or(resolvedTarget) + "_" + std::to_string(match.id)
                                        : resolvedTarget + "_" + std::to_string(match.id);
        }

        targetDoc.update3mfModel();
        targetDoc.rebuildResourceDependencyGraph();
        targetDoc.refreshModelBlocking();
        targetDoc.markFileAsChanged();
        targetDoc.signalStructuralEdit();
        return true;
    }

    namespace
    {
        bool hasShapePort(nodes::Assembly & assembly, std::string const & fnName)
        {
            for (auto const & [fid, model] : assembly.getFunctions())
            {
                if (!model)
                {
                    continue;
                }
                std::string const dname = model->getDisplayName().value_or("");
                std::string const fullName = dname + "_" + std::to_string(fid);
                if (fnName == dname || fnName == fullName)
                {
                    if (auto * endNode = model->getEndNode())
                    {
                        return endNode->parameter().size() > 1
                               && endNode->parameter().find("shape") != endNode->parameter().end();
                    }
                }
            }
            return false;
        }

        bool writeMain3(Document & targetDoc,
                        std::vector<ComposedComponent> const & components,
                        std::string & errorOut)
        {
            if (components.empty())
            {
                errorOut = "No component functions to compose";
                return false;
            }
            auto assembly = targetDoc.getAssembly();
            if (!assembly)
            {
                errorOut = "Target document has no assembly";
                return false;
            }

            nodes::ResourceId const mainId = findMainFunctionId(*assembly);
            if (mainId == 0)
            {
                errorOut = "Target document has no root function";
                return false;
            }

            std::ostringstream snippet;
            snippet << "// Function: main (ID: " << mainId << ") [root]\n";
            snippet << "(vec3 color, float shape) main_" << mainId << "(vec3 pos) {\n";
            snippet << "    color = vec3(0.5, 0.5, 0.5);\n";
            for (std::size_t i = 0; i < components.size(); ++i)
            {
                snippet << "    float d" << i << " = " << components[i].functionName << "(pos)"
                        << (hasShapePort(*assembly, components[i].functionName) ? ".shape" : "")
                        << ";\n";
            }
            snippet << "    float combined = d0;\n";
            for (std::size_t i = 1; i < components.size(); ++i)
            {
                auto const & component = components[i];
                if (component.composition == "difference")
                {
                    snippet << "    combined = max(combined, -d" << i << ");\n";
                }
                else if (component.composition == "intersection")
                {
                    snippet << "    combined = max(combined, d" << i << ");\n";
                }
                else if (component.composition == "smooth_union" && component.blendRadiusMm > 0.0)
                {
                    snippet << "    float k" << i << " = " << component.blendRadiusMm << ";\n";
                    snippet << "    float h" << i << " = clamp(0.5 + 0.5 * (d" << i
                            << " - combined) / k" << i << ", 0.0, 1.0);\n";
                    snippet << "    combined = d" << i << " + (combined - d" << i << ") * h" << i
                            << " - k" << i << " * h" << i << " * (1.0 - h" << i << ");\n";
                }
                else
                {
                    snippet << "    combined = min(combined, d" << i << ");\n";
                }
            }
            snippet << "    shape = combined;\n}\n";

            {
                auto const token = targetDoc.waitForAssemblyToken();
                ExpressionParser parser;
                auto const report = ProgramSnippetApplier::apply(snippet.str(), *assembly, parser);
                if (!report.failed.empty())
                {
                    errorOut = report.failed.front().message;
                    return false;
                }
            }

            targetDoc.update3mfModel();
            targetDoc.rebuildResourceDependencyGraph();
            targetDoc.refreshModelBlocking();
            targetDoc.markFileAsChanged();
            targetDoc.signalStructuralEdit();
            return true;
        }
    } // namespace

    bool composeMain3Union(Document & targetDoc,
                           std::vector<std::string> const & functionNames,
                           std::string & errorOut)
    {
        std::vector<ComposedComponent> components;
        components.reserve(functionNames.size());
        for (auto const & name : functionNames)
        {
            ComposedComponent component;
            component.functionName = name;
            components.push_back(std::move(component));
        }
        return writeMain3(targetDoc, components, errorOut);
    }

    bool composeMain3FromInterfaces(Document & targetDoc,
                                    std::vector<ComposedComponent> const & components,
                                    std::string & errorOut)
    {
        return writeMain3(targetDoc, components, errorOut);
    }
} // namespace gladius::design
