#include "MainComposition.h"

#include "../Document.h"
#include "../ExpressionParser.h"
#include "../ProgramSnippetApplier.h"
#include "../nodes/Assembly.h"
#include "../nodes/Model.h"

#include <sstream>

namespace gladius::design
{
    namespace
    {
        /// @brief Root function of the assembly (`main`), 0 when absent
        nodes::ResourceId findRootMainFunctionId(nodes::Assembly & assembly)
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

        /// @brief True when the function returns a `(color, shape)` record instead of a scalar
        bool hasShapePort(nodes::Assembly & assembly,
                          std::string const & fnName,
                          nodes::ResourceId functionId)
        {
            for (auto const & [fid, model] : assembly.getFunctions())
            {
                if (!model)
                {
                    continue;
                }
                if (functionId != 0 && fid != functionId)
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

        /// @brief Resource id of a function by display name; 0 when it does not exist
        /// @details Display names are not unique, so callers that know the id pass it explicitly;
        ///          this lookup is the fallback for callers that only have a name.
        nodes::ResourceId resolveFunctionId(nodes::Assembly & assembly, std::string const & name)
        {
            nodes::ResourceId firstMatch = 0;
            for (auto const & [fid, model] : assembly.getFunctions())
            {
                if (!model)
                {
                    continue;
                }
                std::string const dname = model->getDisplayName().value_or("");
                if (dname == name || dname + "_" + std::to_string(fid) == name)
                {
                    return fid;
                }
                if (firstMatch == 0 && dname == name)
                {
                    firstMatch = fid;
                }
            }
            return firstMatch;
        }

        /// @brief Call expression of one component, always id-qualified
        std::string callExpression(nodes::Assembly & assembly, ComposedComponent const & component)
        {
            nodes::ResourceId const id = component.functionId != 0
                                           ? component.functionId
                                           : resolveFunctionId(assembly, component.functionName);
            if (id != 0)
            {
                return component.functionName + "_" + std::to_string(id);
            }
            return component.functionName;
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

            nodes::ResourceId const mainId = findRootMainFunctionId(*assembly);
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
                auto const & component = components[i];
                snippet << "    float d" << i << " = " << callExpression(*assembly, component) << "(pos)"
                        << (hasShapePort(*assembly, component.functionName, component.functionId)
                              ? ".shape"
                              : "")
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
