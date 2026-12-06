/**
 * @file MCPServer.cpp
 * @brief Implementation of the MCP server for Gladius
 */

#include "MCPServer.h"
#include "FunctionArgument.h"
#include "MCPApplicationInterface.h"
#include "TimeUtils.h"
#include <cctype>
#include <chrono>
#include <cstdio>
#include <filesystem>
#include <fmt/format.h>
#include <fstream>
#include <iostream>
#include <limits>
#include <set>
#include <thread>
#include <vector>

#ifdef ENABLE_UI_TESTING
#include "imgui.h"
#include "imgui_internal.h"
#endif

#include "../version.h"

using json = nlohmann::json;

namespace gladius::mcp
{
    namespace
    {
        // Minimal Base64 encoder (RFC 4648)
        static const char b64_table[] =
          "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

        std::string base64Encode(const std::vector<unsigned char> & data)
        {
            std::string out;
            out.reserve(((data.size() + 2) / 3) * 4);

            size_t i = 0;
            while (i + 2 < data.size())
            {
                unsigned int triple = (data[i] << 16) | (data[i + 1] << 8) | data[i + 2];
                out.push_back(b64_table[(triple >> 18) & 0x3F]);
                out.push_back(b64_table[(triple >> 12) & 0x3F]);
                out.push_back(b64_table[(triple >> 6) & 0x3F]);
                out.push_back(b64_table[triple & 0x3F]);
                i += 3;
            }

            if (i < data.size())
            {
                unsigned int triple = data[i] << 16;
                bool twoBytes = false;
                if (i + 1 < data.size())
                {
                    triple |= (data[i + 1] << 8);
                    twoBytes = true;
                }

                out.push_back(b64_table[(triple >> 18) & 0x3F]);
                out.push_back(b64_table[(triple >> 12) & 0x3F]);
                if (twoBytes)
                {
                    out.push_back(b64_table[(triple >> 6) & 0x3F]);
                    out.push_back('=');
                }
                else
                {
                    out.push_back('=');
                    out.push_back('=');
                }
            }

            return out;
        }

        std::string guessMimeTypeFromPath(const std::string & path)
        {
            auto dot = path.find_last_of('.');
            if (dot == std::string::npos)
                return "image/png"; // default
            auto ext = path.substr(dot + 1);
            for (auto & c : ext)
                c = static_cast<char>(::tolower(c));
            if (ext == "png")
                return "image/png";
            if (ext == "jpg" || ext == "jpeg")
                return "image/jpeg";
            if (ext == "bmp")
                return "image/bmp";
            if (ext == "gif")
                return "image/gif";
            return "image/png";
        }

        std::vector<unsigned char> readFileBinary(const std::string & path)
        {
            std::ifstream in(path, std::ios::binary);
            if (!in)
                return {};
            in.seekg(0, std::ios::end);
            std::streampos size = in.tellg();
            if (size <= 0)
                return {};
            std::vector<unsigned char> buffer(static_cast<size_t>(size));
            in.seekg(0, std::ios::beg);
            in.read(reinterpret_cast<char *>(buffer.data()), size);
            return buffer;
        }
    } // namespace

    MCPServer::MCPServer(std::shared_ptr<MCPApplicationInterface> app)
        : m_application(app.get())
        , m_applicationShared(std::move(app))
        , m_registry(std::make_shared<gladius::tools::ToolRegistry>())
        , m_executor(*m_registry)
        , m_server(std::make_unique<httplib::Server>())
    {
        setupRoutes();
        setupBuiltinTools();
        // Only print to stdout in HTTP mode
    }

    MCPServer::MCPServer(MCPApplicationInterface * app)
        : m_application(app)
        , m_applicationShared(nullptr)
        , m_registry(std::make_shared<gladius::tools::ToolRegistry>())
        , m_executor(*m_registry)
        , m_server(std::make_unique<httplib::Server>())
    {
        setupRoutes();
        setupBuiltinTools();
        // Only print to stdout in HTTP mode
    }

    MCPServer::~MCPServer()
    {
        stop();
    }

    void MCPServer::registerTool(const std::string & name,
                                 const std::string & description,
                                 const nlohmann::json & schema,
                                 ToolFunction func)
    {
        registerTool(name, description, schema, gladius::tools::ToolPolicy::ModelModification, std::move(func));
    }

    void MCPServer::registerTool(const std::string & name,
                                 const std::string & description,
                                 const nlohmann::json & schema,
                                 gladius::tools::ToolPolicy policy,
                                 ToolFunction func)
    {
        m_registry->registerSyncTool({name, description, schema, policy}, std::move(func));
        // Always log to stderr (stdout is reserved for MCP protocol in stdio mode)
        std::cerr << "Registered MCP tool: " << name << std::endl;
    }

    bool MCPServer::start(int port, TransportType transport)
    {
        if (m_running)
        {
            return false; // Don't print in case we're in stdio mode
        }

        m_transportType = transport;

        if (transport == TransportType::STDIO)
        {
            return startStdio();
        }
        else
        {
            return startHTTP(port);
        }
    }

    bool MCPServer::startStdio()
    {
        if (m_running)
        {
            return false;
        }

        m_transportType = TransportType::STDIO;
        m_running = true;

        // Start stdio processing in a separate thread
        m_stdioThread = std::thread([this]() { runStdioLoop(); });

        return true;
    }

    bool MCPServer::startHTTP(int port)
    {
        if (m_running)
        {
            std::cerr << "MCP Server is already running" << std::endl;
            return false;
        }

        m_transportType = TransportType::HTTP;
        m_port = port;

        // Start server in a separate thread
        m_serverThread = std::thread(
          [this, port]()
          {
              m_running = true;
              std::cerr << "MCP Server starting on port " << port << std::endl;

              if (!m_server->listen("localhost", port))
              {
                  std::cerr << "Failed to start MCP server on port " << port << std::endl;
                  m_running = false;
              }
          });

        // Give the server a moment to start
        std::this_thread::sleep_for(std::chrono::milliseconds(100));

        return m_running;
    }

    void MCPServer::stop()
    {
        bool const wasRunning = m_running.exchange(false);

        if (m_transportType == TransportType::HTTP)
        {
            m_server->stop();
            if (m_serverThread.joinable() && m_serverThread.get_id() != std::this_thread::get_id())
            {
                m_serverThread.join();
            }
        }
        else if (m_transportType == TransportType::STDIO)
        {
            // EOF can stop the loop before stop() is called. Always join a completed
            // stdio thread so its destructor never sees a joinable thread.
            if (m_stdioThread.joinable() && m_stdioThread.get_id() != std::this_thread::get_id())
            {
                m_stdioThread.join();
            }
        }

        m_port = 0;
        if (wasRunning)
        {
            // Log to stderr (stdout may be reserved for MCP protocol)
            std::cerr << "MCP Server stopped" << std::endl;
        }
    }

    bool MCPServer::isRunning() const
    {
        return m_running;
    }

    int MCPServer::getPort() const
    {
        return m_port;
    }

    std::vector<ToolInfo> MCPServer::getRegisteredTools() const
    {
        auto const defs = m_registry->definitions();
        std::vector<ToolInfo> tools;
        tools.reserve(defs.size());
        for (auto const & def : defs)
        {
            tools.push_back({def.name, def.description, def.inputSchema});
        }
        return tools;
    }

    /// Build a minimal usage_example JSON from a tool's inputSchema.
    /// Walks the "properties" object and generates a placeholder value for each
    /// required property based on its declared type.
    static nlohmann::json buildUsageExample(nlohmann::json const & schema)
    {
        nlohmann::json example = nlohmann::json::object();
        if (!schema.contains("properties") || !schema["properties"].is_object())
        {
            return example;
        }
        for (auto const & [key, prop] : schema["properties"].items())
        {
            auto const type = prop.value("type", "string");
            if (type == "integer" || type == "number")
            {
                example[key] = 0;
            }
            else if (type == "boolean")
            {
                example[key] = false;
            }
            else if (type == "array")
            {
                example[key] = nlohmann::json::array();
            }
            else if (type == "object")
            {
                example[key] = nlohmann::json::object();
            }
            else
            {
                auto const desc = prop.value("description", "");
                example[key] = desc.empty() ? "<" + key + ">" : "<" + desc + ">";
            }
        }
        return example;
    }

    /// Return whether a tool payload represents a failed operation.
    static bool isToolError(nlohmann::json const & result)
    {
        if (!result.is_object())
        {
            return false;
        }

        if (result.contains("isError") && result["isError"].is_boolean()
            && result["isError"].get<bool>())
        {
            return true;
        }
        if (result.contains("success") && result["success"].is_boolean()
            && !result["success"].get<bool>())
        {
            return true;
        }
        return result.contains("error") && result["error"].is_string()
               && !result["error"].get<std::string>().empty();
    }

    /// Enrich an error response with a consistent error and usage example.
    static void enrichErrorResponse(nlohmann::json & result,
                                    std::string const & toolName,
                                    gladius::tools::ToolRegistry const & registry)
    {
        if (!isToolError(result))
        {
            return;
        }
        if (!result.contains("success"))
        {
            result["success"] = false;
        }
        if ((!result.contains("error") || !result["error"].is_string()
             || result["error"].get<std::string>().empty())
            && result.contains("message") && result["message"].is_string())
        {
            result["error"] = result["message"];
        }
        if (!result.contains("usage_example"))
        {
            if (auto const tool = registry.getTool(toolName))
            {
                auto const def = tool->definition();
                if (!def.inputSchema.empty())
                {
                    result["usage_example"] = buildUsageExample(def.inputSchema);
                }
            }
        }
    }

    nlohmann::json MCPServer::executeTool(const std::string & toolName,
                                          const nlohmann::json & params)
    {
        if (!m_registry->hasTool(toolName))
        {
            return {{"success", false}, {"error", "Tool not found: " + toolName}};
        }

        io::CancellationToken noCancel;
        auto result = m_executor.executeSync(toolName, params, noCancel);
        enrichErrorResponse(result, toolName, *m_registry);
        return result;
    }

    void MCPServer::setupRoutes()
    {
        // Enable CORS for web-based MCP clients
        m_server->set_default_headers({{"Access-Control-Allow-Origin", "*"},
                                       {"Access-Control-Allow-Methods", "POST, GET, OPTIONS"},
                                       {"Access-Control-Allow-Headers", "Content-Type"}});

        // Handle OPTIONS requests for CORS
        m_server->Options("/.*", [](const httplib::Request &, httplib::Response & res) { return; });

        // Main JSON-RPC endpoint
        m_server->Post("/",
                       [this](const httplib::Request & req, httplib::Response & res)
                       { handleJSONRPC(req, res); });

        // Health check endpoint
        m_server->Get("/health",
                      [this](const httplib::Request &, httplib::Response & res)
                      {
                          json response = {{"status", "ok"},
                                           {"server", "Gladius MCP Server"},
                                           {"running", m_running.load()},
                                           {"tools_count", m_registry->size()}};
                          res.set_content(response.dump(), "application/json");
                      });
    }

    void MCPServer::handleJSONRPC(const httplib::Request & req, httplib::Response & res)
    {
        try
        {
            json request = json::parse(req.body);
            json response;

            // Check for required fields
            if (!request.contains("method"))
            {
                response = createErrorResponse(0, -32600, "Invalid Request - missing method");
            }
            else
            {
                std::string method = request["method"];
                int id = request.value("id", 0);

                if (method == "initialize")
                {
                    response = handleInitialize(request);
                }
                else if (method == "tools/list")
                {
                    response = handleListTools(request);
                }
                else if (method == "tools/call")
                {
                    response = handleCallTool(request);
                }
                else
                {
                    response = createErrorResponse(id, -32601, "Method not found: " + method);
                }
            }

            res.set_content(response.dump(), "application/json");
        }
        catch (const json::parse_error & e)
        {
            json errorResponse =
              createErrorResponse(0, -32700, "Parse error: " + std::string(e.what()));
            res.set_content(errorResponse.dump(), "application/json");
        }
        catch (const std::exception & e)
        {
            json errorResponse =
              createErrorResponse(0, -32603, "Internal error: " + std::string(e.what()));
            res.set_content(errorResponse.dump(), "application/json");
        }
    }

    json MCPServer::handleInitialize(const json & request)
    {
        std::string const serverVersion = std::to_string(gladius::Version::major) + "." +
                                          std::to_string(gladius::Version::minor) + "." +
                                          std::to_string(gladius::Version::revision);
        json response = {
          {"jsonrpc", "2.0"},
          {"id", request.value("id", 0)},
          {"result",
           {{"protocolVersion", "2024-11-05"},
            {"capabilities", {{"tools", json::object()}}},
            {"serverInfo", {{"name", "Gladius MCP Server"}, {"version", serverVersion}}}}}};

        return response;
    }

    json MCPServer::handleListTools(const json & request)
    {
        json tools = json::array();

        for (const auto & def : m_registry->definitions())
        {
            tools.push_back({{"name", def.name},
                             {"description", def.description},
                             {"inputSchema", def.inputSchema}});
        }

        json response = {{"jsonrpc", "2.0"}, {"result", {{"tools", tools}}}};

        if (request.contains("id"))
        {
            response["id"] = request["id"];
        }

        return response;
    }

    json MCPServer::handleCallTool(const json & request)
    {
        try
        {
            if (!request.contains("params") || !request["params"].contains("name"))
            {
                return createErrorResponse(request.contains("id") ? request["id"] : json(nullptr),
                                           -32602,
                                           "Invalid params - missing tool name");
            }

            std::string toolName = request["params"]["name"];

            if (!m_registry->hasTool(toolName))
            {
                // Build the tool list directly from the canonical registry so it is always
                // complete regardless of which tools were compiled or registered.
                auto const defs = m_registry->definitions();
                std::vector<std::string> availableTools;
                availableTools.reserve(defs.size());
                for (auto const & def : defs)
                {
                    availableTools.push_back(def.name);
                }
                std::sort(availableTools.begin(), availableTools.end());

                std::string msg = "Tool not found: " + toolName + "\n\nAvailable tools:\n";
                for (auto const & name : availableTools)
                {
                    msg += "  " + name + "\n";
                }

                return createErrorResponse(
                  request.contains("id") ? request["id"] : json(nullptr), -32601, msg);
            }

            json params = request["params"].value("arguments", json::object());
            json result = executeTool(toolName, params);
            bool const toolCallFailed = isToolError(result);

            json response = {
              {"jsonrpc", "2.0"},
              {"result", json::object()}
            };

            if (result.is_object() && result.contains("content") && result["content"].is_array())
            {
                response["result"]["content"] = result["content"];
                // Preserve isError flag if present
                if (result.contains("isError") && result["isError"].is_boolean())
                {
                    response["result"]["isError"] = result["isError"];
                }
                if (toolCallFailed)
                {
                    response["result"]["isError"] = true;
                }
            }
            else
            {
                response["result"]["content"] = {{{"type", "text"}, {"text", result.dump(2)}}};
                if (toolCallFailed)
                {
                    response["result"]["isError"] = true;
                }
            }

            if (request.contains("id"))
            {
                response["id"] = request["id"];
            }

            return response;
        }
        catch (const std::exception & e)
        {
            return createErrorResponse(request.contains("id") ? request["id"] : json(nullptr),
                                       -32603,
                                       "Tool execution error: " + std::string(e.what()));
        }
    }

    json MCPServer::createErrorResponse(const nlohmann::json & id,
                                        int code,
                                        const std::string & message) const
    {
        return {{"jsonrpc", "2.0"}, {"id", id}, {"error", {{"code", code}, {"message", message}}}};
    }

    void MCPServer::setupBuiltinTools()
    {
        // ===================================================================
        // MINIMAL 3MF VOLUMETRIC EXTENSION TOOL SET
        // Essential tools for authoring 3MF files with volumetric extension
        // ===================================================================

        // BASIC STATUS & CONNECTIVITY
        registerTool(
          "get_status",
          "Get the current status of Gladius application and project state",
          {{"type", "object"}, {"properties", json::object()}, {"required", json::array()}},
          [this](const json & params) -> json
          {
              auto const serverTime = formatIso8601Utc(std::chrono::system_clock::now());

              return {{"application", m_application->getApplicationName()},
                      {"version", m_application->getVersion()},
                      {"status", m_application->getStatus()},
                      {"is_running", m_application->isRunning()},
                      {"has_active_document", m_application->hasActiveDocument()},
                      {"headless", m_application->isHeadlessMode()},
                      {"ui_running", m_application->isUIRunning()},
                      {"active_document_path", m_application->getActiveDocumentPath()},
                      {"server_time", serverTime}};
          });

        // MODEL STRUCTURE INSPECTION
        registerTool(
          "get_3mf_structure",
          "Get a comprehensive listing of the current 3MF model structure (build items and "
          "resources)",
          {{"type", "object"}, {"properties", json::object()}, {"required", json::array()}},
          [this](const json & params) -> json
          {
              if (!m_application)
              {
                  return {{"success", false}, {"error", "No application available"}};
              }
              auto result = m_application->get3MFStructure();
              return result;
          });

        // DOCUMENT MANAGEMENT (3MF FILES)
        registerTool(
          "create_document",
          "Create a new 3MF document with volumetric extension support",
          {{"type", "object"}, {"properties", json::object()}, {"required", json::array()}},
          [this](const json & params) -> json
          {
              bool success = m_application->createNewDocument();
              return {
                {"success", success},
                {"message", success ? "New 3MF document created" : "Failed to create document"}};
          });

        registerTool(
          "open_document",
          "Open a 3MF document from file",
          {{"type", "object"},
           {"properties",
            {{"path", {{"type", "string"}, {"description", "Path to the 3MF file to open"}}}}},
           {"required", {"path"}}},
          [this](const json & params) -> json
          {
              std::string path = params["path"];
              bool success = m_application->openDocument(path);
              return {{"success", success}, {"path", path}};
          });

        registerTool(
          "save_document_as",
          "Save the current document as a 3MF file",
          {{"type", "object"},
           {"properties",
            {{"path", {{"type", "string"}, {"description", "Path where to save the 3MF file"}}}}},
           {"required", {"path"}}},
          [this](const json & params) -> json
          {
              if (!params.contains("path") || params["path"].is_null())
              {
                  return {{"error", "Missing required parameter: path"}};
              }
              std::string path = params["path"];
              bool success = m_application->saveDocumentAs(path);
              json result = {{"success", success}, {"path", path}};
              if (!success)
              {
                  result["message"] = m_application->getLastErrorMessage();
              }
              return result;
          });

        registerTool(
          "save_document",
          "Save the current document to its existing file",
          {{"type", "object"}, {"properties", json::object()}, {"required", json::array()}},
          [this](const json & params) -> json
          {
              bool success = m_application->saveDocument();
              json result = {{"success", success}};
              if (success)
              {
                  result["path"] = m_application->getActiveDocumentPath();
              }
              else
              {
                  result["message"] = m_application->getLastErrorMessage();
              }
              return result;
          });

        // VOLUMETRIC FUNCTIONS (Core of 3MF Volumetric Extension)
        {
            // Build schema explicitly to avoid brace mismatches
            json createFromExprSchema;
            createFromExprSchema["type"] = "object";
            json props;
            props["name"] = {{"type", "string"}, {"description", "Function name"}};
            {
                json expr;
                expr["type"] = "string";
                expr["description"] =
                  "Expression syntax (not GLSL):\n"
                  "- Variables: x, y, z (3D coordinates)\n"
                  "- Or use a vec3 argument and component access: pos.x, pos.y, pos.z\n"
                  "- Operators: +, -, *, /\n"
                  "- Functions: sin(), cos(), tan(), sqrt(), abs(), exp(), log(), pow(base, exp)\n"
                  "- Constants: pi, e\n"
                  "- Grouping: parentheses (x + y) * z\n\n"
                  "Notes: no comments, no semicolons, no vector literals, no GLSL built-ins like "
                  "length(). The `^` operator for power is NOT supported, use `pow()` instead.\n\n"
                  "Examples:\n"
                  "- Gyroid: sin(x)*cos(y) + sin(y)*cos(z) + sin(z)*cos(x)\n"
                  "- Sphere (r=5): sqrt(x*x + y*y + z*z) - 5\n"
                  "- Torus: pow(sqrt(x*x + y*y) - 10, 2) + z*z - 4\n"
                  "- Scaled wave (period 10 mm): sin(x*2*pi/10)*cos(y*2*pi/10)";
                expr["examples"] =
                  json::array({"sin(x)*cos(y) + sin(y)*cos(z) + sin(z)*cos(x)",
                               "sqrt(x*x + y*y + z*z) - 5",
                               "pow(sqrt(x*x + y*y) - 10, 2) + z*z - 4",
                               "sin(x*2*pi/10)*cos(y*2*pi/10)",
                               "max(sqrt(x*x+y*y+z*z) - 123, sin(2*pi*x/30)*cos(2*pi*y/30) + "
                               "sin(2*pi*y/30)*cos(2*pi*z/30) + sin(2*pi*z/30)*cos(2*pi*x/30))"});
                props["expression"] = expr;
            }
            json itemsProps;
            itemsProps["name"] = {{"type", "string"}, {"description", "Argument name"}};
            {
                json typeProp;
                typeProp["type"] = "string";
                typeProp["enum"] = json::array({"float", "vec3"});
                typeProp["description"] =
                  "Argument type. The possible values are 'float' and 'vec3'. If you want to use "
                  "component access (e.g., pos.x), pass a vec3 "
                  "argument and reference it by that name (e.g., name=pos, type=vec3). "
                  "Alternatively, you can rely on the implicit coordinate variables x, y, z.";
                itemsProps["type"] = typeProp;
            }
            json itemsObj;
            itemsObj["type"] = "object";
            itemsObj["properties"] = itemsProps;
            itemsObj["required"] = json::array({"name", "type"});

            json arguments;
            arguments["type"] = "array";
            arguments["items"] = itemsObj;
            arguments["description"] = "Function input arguments";

            props["arguments"] = arguments;

            createFromExprSchema["properties"] = props;
            createFromExprSchema["required"] = json::array({"name", "expression"});

            registerTool(
              "create_function_from_expression",
              "Create a volumetric function from a simple math expression (not GLSL). Supported: "
              "variables x,y,z or component access like pos.x/pos.y/pos.z (if you pass a vec3 "
              "argument), operators + - * /, functions sin, cos, tan, sqrt, abs, exp, log, pow, "
              "constants "
              "pi and e, and parentheses. The ^ operator for power is NOT supported, use pow(). No "
              "comments (//, /* */), no semicolons, and no "
              "GLSL-specific "
              "constructs.",
              createFromExprSchema,
              [this](const json & params) -> json
              {
                  if (!params.contains("name"))
                  {
                      return {{"success", false}, {"error", "Missing required parameter: name"}};
                  }

                  if (!params.contains("expression"))
                  {
                      return {{"success", false},
                              {"error", "Missing required parameter: expression"}};
                  }

                  std::string name = params["name"];
                  std::string expression = params["expression"];
                  std::string outputType = params.value("output_type", "float");

                  // Parse arguments if provided
                  std::vector<FunctionArgument> arguments;
                  if (params.contains("arguments") && params["arguments"].is_array())
                  {
                      for (const auto & argJson : params["arguments"])
                      {
                          std::string argName = argJson["name"];
                          std::string argType = argJson["type"];
                          ArgumentType type = (argType == "float" || argType == "scalar")
                                                ? ArgumentType::Scalar
                                                : ArgumentType::Vector;
                          arguments.emplace_back(argName, type);
                      }
                  }

                  auto result = m_application->createFunctionFromExpression(
                    name, expression, outputType, arguments, "");

                  if (result.first)
                  {
                      json response = {{"success", true},
                                       {"function_name", name},
                                       {"expression", expression},
                                       {"output_type", outputType},
                                       {"resource_id", result.second},
                                       {"function_id", result.second}};

                      // Add automatic validation after function creation
                      json validationOptions = {{"compile", false}, {"max_messages", 10}};
                      auto validation = m_application->validateModel(validationOptions);
                      if (!validation.value("success", false))
                      {
                          response["validation"] = validation;
                      }

                      return response;
                  }
                  else
                  {
                      std::string error_message = m_application->getLastErrorMessage();
                      if (error_message.find('^') != std::string::npos)
                      {
                          error_message += "\nNote: The `^` operator for power is not supported. "
                                           "Please use `pow(base, exponent)`.";
                      }
                      return {{"success", false}, {"error", error_message}};
                  }
              });
        }

        // CREATE FUNCTION FROM SNIPPET (multi-line with assignments, if→select, return)
        {
            json snippetSchema;
            snippetSchema["type"] = "object";

            json props;
            props["name"] = {{"type", "string"},
                            {"description", "Name for the new function"}};
            props["snippet"] = {
              {"type", "string"},
              {"description",
               "Multi-line snippet. Supports: float variable assignments "
               "(float x = expr;), if(cond) a else b → select node, "
               "return expr; as last statement. Operators: + - * /, "
               "functions: sin, cos, tan, asin, acos, atan, atan2, sqrt, abs, exp, log, pow, "
               "mod, fmod, min, max, clamp. Component access: pos.x, pos.y, pos.z."}};
            props["output_type"] = {{"type", "string"},
                                   {"description", "Output type: 'float' (default) or 'vec3'"},
                                   {"default", "float"}};

            // Arguments (same schema as expression tool)
            json itemsProps;
            itemsProps["name"] = {{"type", "string"}, {"description", "Argument name"}};
            {
                json typeProp;
                typeProp["type"] = "string";
                typeProp["enum"] = json::array({"float", "vec3"});
                typeProp["description"] = "Argument type: 'float' or 'vec3'.";
                itemsProps["type"] = typeProp;
            }
            json itemsObj;
            itemsObj["type"] = "object";
            itemsObj["properties"] = itemsProps;
            itemsObj["required"] = json::array({"name", "type"});

            json arguments;
            arguments["type"] = "array";
            arguments["items"] = itemsObj;
            arguments["description"] = "Function input arguments";
            props["arguments"] = arguments;

            snippetSchema["properties"] = props;
            snippetSchema["required"] = json::array({"name", "snippet"});

            registerTool(
              "create_function_from_snippet",
              "Create a volumetric function from a multi-line snippet. Unlike "
              "create_function_from_expression (single expression only), this tool supports "
              "multiple lines with: float variable assignments (float x = expr;), "
              "if→select conversion (if(a<b) c else d → select node), "
              "and a final return statement. All math operators and functions from the "
              "expression tool are supported. Use this for complex functions that need "
              "intermediate variables.",
              snippetSchema,
              [this](const json & params) -> json
              {
                  if (!params.contains("name"))
                  {
                      return {{"success", false}, {"error", "Missing required parameter: name"}};
                  }
                  if (!params.contains("snippet"))
                  {
                      return {{"success", false},
                              {"error", "Missing required parameter: snippet"}};
                  }

                  std::string name = params["name"];
                  std::string snippet = params["snippet"];
                  std::string outputType = params.value("output_type", "float");

                  std::vector<FunctionArgument> arguments;
                  if (params.contains("arguments") && params["arguments"].is_array())
                  {
                      for (const auto & argJson : params["arguments"])
                      {
                          std::string argName = argJson["name"];
                          std::string argType = argJson["type"];
                          ArgumentType type = (argType == "float" || argType == "scalar")
                                                ? ArgumentType::Scalar
                                                : ArgumentType::Vector;
                          arguments.emplace_back(argName, type);
                      }
                  }

                  auto result = m_application->createFunctionFromSnippet(
                    name, snippet, outputType, arguments, "");

                  if (result.first)
                  {
                      json response = {{"success", true},
                                       {"function_name", name},
                                       {"snippet", snippet},
                                       {"output_type", outputType},
                                       {"resource_id", result.second},
                                       {"function_id", result.second}};

                      json validationOptions = {{"compile", false}, {"max_messages", 10}};
                      auto validation = m_application->validateModel(validationOptions);
                      if (!validation.value("success", false))
                      {
                          response["validation"] = validation;
                      }

                      return response;
                  }
                  else
                  {
                      return {{"success", false},
                              {"error", m_application->getLastErrorMessage()}};
                  }
              });
        }

        // GET/SET FUNCTION SNIPPET (code view for functions)
        {
            json getSnippetSchema;
            getSnippetSchema["type"] = "object";
            getSnippetSchema["properties"] = {
              {"function_id",
               {{"type", "integer"}, {"description", "Resource ID of the function"}}}};
            getSnippetSchema["required"] = json::array({"function_id"});

            registerTool(
              "get_function_snippet",
              "Get the GLSL-like code representation of a function's node graph. "
              "Returns a multi-line snippet with variable assignments and a return statement.",
              getSnippetSchema,
              [this](json const & params) -> json
              {
                  uint32_t functionId = params["function_id"];
                  return m_application->getFunctionSnippet(functionId);
              });

            json setSnippetSchema;
            setSnippetSchema["type"] = "object";
            json setProps;
            setProps["function_id"] = {
              {"type", "integer"}, {"description", "Resource ID of the function to update"}};
            setProps["snippet"] = {
              {"type", "string"},
              {"description",
               "GLSL-like code snippet. Supports assignments, math ops, vec3(), "
               "dot(), cross(), and return statement."}};
            setProps["output_type"] = {
              {"type", "string"},
              {"description", "Output type: 'float' (default) or 'vec3'"},
              {"default", "float"}};
            setProps["arguments"] = {
              {"type", "array"},
              {"description", "Function arguments [{name, type}]"},
              {"items",
               {{"type", "object"},
                {"properties",
                 {{"name", {{"type", "string"}}}, {"type", {{"type", "string"}}}}}}}};
            setSnippetSchema["properties"] = setProps;
            setSnippetSchema["required"] = json::array({"function_id", "snippet"});

            registerTool(
              "set_function_snippet",
              "Replace a function's node graph from a GLSL-like code snippet. "
              "Parses the snippet, validates it, and replaces the graph. "
              "Returns the normalized snippet on success.",
              setSnippetSchema,
              [this](json const & params) -> json
              {
                  uint32_t functionId = params["function_id"];
                  std::string snippet = params["snippet"];
                  std::string outputType = params.value("output_type", "float");

                  std::vector<FunctionArgument> arguments;
                  if (params.contains("arguments") && params["arguments"].is_array())
                  {
                      for (auto const & argJson : params["arguments"])
                      {
                          std::string argName = argJson["name"];
                          std::string argType = argJson["type"];
                          ArgumentType type = (argType == "float" || argType == "scalar")
                                                ? ArgumentType::Scalar
                                                : ArgumentType::Vector;
                          arguments.emplace_back(argName, type);
                      }
                  }

                  return m_application->setFunctionSnippet(
                    functionId, snippet, outputType, arguments);
              });

            // get_program_snippet: whole-program code listing
            json programSnippetSchema;
            programSnippetSchema["type"] = "object";
            programSnippetSchema["properties"] = json::object();
            programSnippetSchema["required"] = json::array();

            registerTool(
              "get_program_snippet",
              "Get the entire document as a single GLSL-like code listing with all "
              "functions in dependency order. Useful for understanding the full program.",
              programSnippetSchema,
              [this](json const & /*params*/) -> json
              {
                  return m_application->getProgramSnippet();
              });

            // set_program_snippet: replace all functions from a multi-function listing
            json setProgramSchema;
            setProgramSchema["type"] = "object";
            json setProgramProps;
            setProgramProps["snippet"] = {
              {"type", "string"},
              {"description",
               "Multi-function GLSL-like code listing. Each function block must have "
               "a '// Function: name (ID: num)' header followed by the function body."}};
            setProgramSchema["properties"] = setProgramProps;
            setProgramSchema["required"] = json::array({"snippet"});

            registerTool(
              "set_program_snippet",
              "Replace all function graphs from a multi-function GLSL-like code listing. "
              "Each function must include a comment header with display name and ID. "
              "The listing is applied all-or-nothing: if any function fails to convert, "
              "nothing changes and every problem is reported in 'failed'. Functions whose "
              "body contains unsupported nodes are reported in 'skipped' and keep their "
              "previous graph. Cross-function calls must use the qualified form "
              "'name_<ID>' (e.g. 'box_7'), otherwise the error names the required form. "
              "Returns the normalized program plus 'parsed', 'failed' and 'skipped' lists.",
              setProgramSchema,
              [this](json const & params) -> json
              {
                  std::string snippet = params["snippet"];
                  return m_application->setProgramSnippet(snippet);
              });

            // evaluate_function: evaluate a function at sample points on the active compute backend
            json evalFuncSchema;
            evalFuncSchema["type"] = "object";
            json evalProps;
            evalProps["function_id"] = {
              {"type", "integer"},
              {"description", "ModelResourceID of the function to evaluate"}};
            evalProps["samples"] = {
              {"type", "array"},
              {"description",
               "Array of sample point objects mapping argument names to values. "
               "For vec3 args use [x,y,z], for scalar args use a number."},
              {"items", {{"type", "object"}}},
              {"minItems", 1},
              {"maxItems", 1000}};
            evalFuncSchema["properties"] = evalProps;
            evalFuncSchema["required"] = json::array({"function_id", "samples"});

            registerTool(
              "evaluate_function",
              "Evaluate a volumetric function at 3D sample points and return numeric results. "
              "Runs on the active compute backend (OpenCL or WebGPU).",
              evalFuncSchema,
              [this](json const & params) -> json
              {
                  uint32_t functionId = params["function_id"];
                  auto const & samples = params["samples"];
                  return m_application->evaluateFunction(functionId, samples);
              });
        }

        // LEVEL SETS (Convert functions to 3D geometry for 3MF)
        registerTool(
          "create_levelset",
          "Create a level set from a volumetric function - converts function to 3D geometry for "
          "3MF. The bounding box defines the evaluation domain for the SDF function.",
          {{"type", "object"},
           {"properties",
            {{"function_id",
              {{"type", "integer"}, {"description", "Resource ID of the volumetric function"}}},
             {"min_point",
              {{"type", "array"},
               {"items", {{"type", "number"}}},
               {"minItems", 3},
               {"maxItems", 3},
               {"description",
                "Minimum corner [x,y,z] of the bounding box (default: [-10,-10,-10])"}}},
             {"max_point",
              {{"type", "array"},
               {"items", {{"type", "number"}}},
               {"minItems", 3},
               {"maxItems", 3},
               {"description",
                "Maximum corner [x,y,z] of the bounding box (default: [10,10,10])"}}}
            }},
           {"required", {"function_id"}}},
          [this](const json & params) -> json
          {
              uint32_t function_id = params["function_id"];
              std::array<float, 3> minPoint = {-10.f, -10.f, -10.f};
              std::array<float, 3> maxPoint = {10.f, 10.f, 10.f};
              if (params.contains("min_point") && params["min_point"].is_array() &&
                  params["min_point"].size() == 3)
              {
                  for (int i = 0; i < 3; ++i)
                  {
                      minPoint[i] = params["min_point"][i].get<float>();
                  }
              }
              if (params.contains("max_point") && params["max_point"].is_array() &&
                  params["max_point"].size() == 3)
              {
                  for (int i = 0; i < 3; ++i)
                  {
                      maxPoint[i] = params["max_point"][i].get<float>();
                  }
              }
              auto result = m_application->createLevelSet(function_id, minPoint, maxPoint);

              if (result.first)
              {
                  json response = {{"success", true},
                                   {"function_id", function_id},
                                   {"resource_id", result.second}};

                  // Add automatic validation after level set creation
                  json validationOptions = {{"compile", false}, {"max_messages", 10}};
                  auto validation = m_application->validateModel(validationOptions);
                  if (!validation.value("success", false))
                  {
                      response["validation"] = validation;
                  }

                  return response;
              }
              else
              {
                  return {{"success", false}, {"error", m_application->getLastErrorMessage()}};
              }
          });

        // IMAGE3D SUPPORT (For FunctionFromImage3D - 3MF Volumetric Extension requirement)
        registerTool(
          "create_image3d_function",
          "Create a function from 3D image data - supports FunctionFromImage3D in 3MF volumetric "
          "extension",
          {{"type", "object"},
           {"properties",
            {{"name", {{"type", "string"}, {"description", "Function name"}}},
             {"image_path", {{"type", "string"}, {"description", "Path to image stack directory"}}},
             {"value_scale",
              {{"type", "number"}, {"description", "Scaling factor for image values"}}},
             {"value_offset", {{"type", "number"}, {"description", "Offset for image values"}}}}},
           {"required", {"name", "image_path"}}},
          [this](const json & params) -> json
          {
              std::string name = params["name"];
              std::string image_path = params["image_path"];
              float scale = params.value("value_scale", 1.0f);
              float offset = params.value("value_offset", 0.0f);

              auto result = m_application->createImage3DFunction(name, image_path, scale, offset);

              if (result.first)
              {
                  json response = {{"success", true},
                                   {"function_name", name},
                                   {"image_path", image_path},
                                   {"scale", scale},
                                   {"offset", offset},
                                   {"resource_id", result.second}};

                  // Add automatic validation after Image3D function creation
                  json validationOptions = {{"compile", false}, {"max_messages", 10}};
                  auto validation = m_application->validateModel(validationOptions);
                  if (!validation.value("success", false))
                  {
                      response["validation"] = validation;
                  }

                  return response;
              }
              else
              {
                  return {{"success", false}, {"error", m_application->getLastErrorMessage()}};
              }
          });

        // VOLUMETRIC DATA (Properties attached to functions - 3MF Volumetric Extension)
        registerTool(
          "create_volumetric_color",
          "Create volumetric color data from a function - part of 3MF volumetric extension",
          {{"type", "object"},
           {"properties",
            {{"function_id",
              {{"type", "integer"},
               {"description", "Resource ID of function that defines color distribution"}}},
             {"channel",
              {{"type", "string"},
               {"enum", {"red", "green", "blue", "color"}},
               {"description", "Color channel from function"}}}}},
           {"required", {"function_id", "channel"}}},
          [this](const json & params) -> json
          {
              uint32_t function_id = params["function_id"];
              std::string channel = params["channel"];

              auto result = m_application->createVolumetricColor(function_id, channel);

              if (result.first)
              {
                  json response = {{"success", true},
                                   {"function_id", function_id},
                                   {"channel", channel},
                                   {"resource_id", result.second}};

                  // Add automatic validation after volumetric color creation
                  json validationOptions = {{"compile", false}, {"max_messages", 10}};
                  auto validation = m_application->validateModel(validationOptions);
                  if (!validation.value("success", false))
                  {
                      response["validation"] = validation;
                  }

                  return response;
              }
              else
              {
                  return {{"success", false}, {"error", m_application->getLastErrorMessage()}};
              }
          });

        registerTool(
          "create_volumetric_property",
          "Create custom volumetric property data from a function - part of 3MF volumetric "
          "extension",
          {{"type", "object"},
           {"properties",
            {{"property_name",
              {{"type", "string"}, {"description", "Name of the custom property"}}},
             {"function_id",
              {{"type", "integer"},
               {"description", "Resource ID of function that defines property distribution"}}},
             {"channel", {{"type", "string"}, {"description", "Channel from function to use"}}}}},
           {"required", {"property_name", "function_id", "channel"}}},
          [this](const json & params) -> json
          {
              std::string property_name = params["property_name"];
              uint32_t function_id = params["function_id"];
              std::string channel = params["channel"];

              auto result =
                m_application->createVolumetricProperty(property_name, function_id, channel);

              if (result.first)
              {
                  json response = {{"success", true},
                                   {"property_name", property_name},
                                   {"function_id", function_id},
                                   {"channel", channel},
                                   {"resource_id", result.second}};

                  // Add automatic validation after volumetric property creation
                  json validationOptions = {{"compile", false}, {"max_messages", 10}};
                  auto validation = m_application->validateModel(validationOptions);
                  if (!validation.value("success", false))
                  {
                      response["validation"] = validation;
                  }

                  return response;
              }
              else
              {
                  return {{"success", false}, {"error", m_application->getLastErrorMessage()}};
              }
          });

        // PARAMETER MANAGEMENT
        registerTool("set_parameter",
                     "Set a parameter value in the document",
                     {{"type", "object"},
                      {"properties",
                       {{"model_id", {{"type", "integer"}, {"description", "Model ID"}}},
                        {"node_name", {{"type", "string"}, {"description", "Node name"}}},
                        {"parameter_name", {{"type", "string"}, {"description", "Parameter name"}}},
                        {"value", {{"description", "Parameter value (number or string)"}}},
                        {"type",
                         {{"type", "string"},
                          {"enum", {"float", "string"}},
                          {"description", "Parameter type"}}}}},
                      {"required", {"model_id", "node_name", "parameter_name", "value", "type"}}},
                     [this](const json & params) -> json
                     {
                         uint32_t model_id = params["model_id"];
                         std::string node_name = params["node_name"];
                         std::string parameter_name = params["parameter_name"];
                         std::string type = params["type"];
                         auto value = params["value"];

                         bool success = false;
                         if (type == "float")
                         {
                             float float_value = value;
                             success = m_application->setFloatParameter(
                               model_id, node_name, parameter_name, float_value);
                         }
                         else if (type == "string")
                         {
                             // Coerce non-string JSON values to string when type="string".
                             // MCP clients may send numeric values like 19 instead of "19"
                             // for metadata fields such as library-functions.
                             std::string string_value;
                             if (value.is_string())
                             {
                                 string_value = value.get<std::string>();
                             }
                             else if (value.is_number_integer())
                             {
                                 string_value = std::to_string(value.get<long long>());
                             }
                             else if (value.is_number_float())
                             {
                                 string_value = std::to_string(value.get<double>());
                             }
                             else
                             {
                                 string_value = value.dump();
                             }
                             success = m_application->setStringParameter(
                               model_id, node_name, parameter_name, string_value);
                         }

                         if (success)
                         {
                             return {{"success", true},
                                     {"model_id", model_id},
                                     {"node_name", node_name},
                                     {"parameter_name", parameter_name},
                                     {"value", value},
                                     {"type", type}};
                         }
                         else
                         {
                             return {{"success", false},
                                     {"error", m_application->getLastErrorMessage()}};
                         }
                     });

        // MODEL VALIDATION (Two-phase: graph sync + compute backend shader compile)
        registerTool("validate_model",
                     "Validate the model in two phases: 1) graphs/lib3mf update, 2) compute "
                     "backend shader compile; returns diagnostics",
                     {{"type", "object"},
                      {"properties",
                       {{"compile",
                         {{"type", "boolean"},
                          {"description", "If true, run the compute backend compile phase "
                                          "(default true)"}}},
                        {"max_messages",
                         {{"type", "integer"},
                          {"description", "Max diagnostic messages to include (default 50)"}}}}},
                      {"required", nlohmann::json::array()}},
                     [this](const json & params) -> json
                     {
                         if (!m_application)
                         {
                             return {{"success", false}, {"error", "No application available"}};
                         }
                         return m_application->validateModel(params);
                     });

        // BUILD ITEM MODIFICATION
        registerTool(
          "set_build_item_object",
          "Modify an existing build item to reference a different object (by ModelResourceID)",
          {{"type", "object"},
           {"properties",
            {{"build_item_index",
              {{"type", "integer"}, {"description", "Zero-based index in build list"}}},
             {"object_id",
              {{"type", "integer"},
               {"description", "ModelResourceID of target object (mesh/components/levelset)"}}}}},
           {"required", {"build_item_index", "object_id"}}},
          [this](const json & params) -> json
          {
              uint32_t idx = params.value("build_item_index", 0);
              uint32_t objId = params.value("object_id", 0);
              bool ok = m_application->setBuildItemObjectByIndex(idx, objId);
              json out = {{"success", ok}};
              if (!ok)
              {
                  out["message"] = m_application->getLastErrorMessage();
              }
              return out;
          });

        registerTool("set_build_item_transform",
                     "Set the transform (4x3 row-major) of an existing build item by index",
                     {{"type", "object"},
                      {"properties",
                       {{"build_item_index",
                         {{"type", "integer"}, {"description", "Zero-based index in build list"}}},
                        {"transform",
                         {{"type", "array"},
                          {"minItems", 12},
                          {"maxItems", 12},
                          {"items", {{"type", "number"}}},
                          {"description", "4x3 matrix row-major: r0c0,r0c1,r0c2,r1c0,...,r3c2"}}}}},
                      {"required", {"build_item_index", "transform"}}},
                     [this](const json & params) -> json
                     {
                         uint32_t idx = params.value("build_item_index", 0);
                         std::array<float, 12> tr{};
                         auto arr = params["transform"];
                         for (size_t i = 0; i < 12 && i < arr.size(); ++i)
                         {
                             tr[i] = static_cast<float>(arr[i]);
                         }
                         bool ok = m_application->setBuildItemTransformByIndex(idx, tr);
                         json out = {{"success", ok}};
                         if (!ok)
                         {
                             out["message"] = m_application->getLastErrorMessage();
                         }
                         return out;
                     });

        // LEVELSET MODIFICATION
        registerTool(
          "modify_levelset",
          "Modify a level set's referenced function and/or output channel",
          {{"type", "object"},
           {"properties",
            {{"levelset_id",
              {{"type", "integer"}, {"description", "ModelResourceID of the level set"}}},
             {"function_id",
              {{"type", "integer"}, {"description", "Optional function ModelResourceID"}}},
             {"channel", {{"type", "string"}, {"description", "Optional output channel name"}}}}},
           {"required", {"levelset_id"}}},
          [this](const json & params) -> json
          {
              uint32_t lsId = params.value("levelset_id", 0);
              std::optional<uint32_t> fnId;
              if (params.contains("function_id") && !params["function_id"].is_null())
              {
                  fnId = params["function_id"].get<uint32_t>();
              }
              std::optional<std::string> channel;
              if (params.contains("channel") && !params["channel"].is_null())
              {
                  channel = params["channel"].get<std::string>();
              }
              bool ok = m_application->modifyLevelSet(lsId, fnId, channel);
              json out = {{"success", ok}};
              if (!ok)
              {
                  out["message"] = m_application->getLastErrorMessage();
              }
              return out;
          });

        // ===================================================================
        // RENDERING TOOLS
        // Create high-quality renderings and exports of 3MF models
        // ===================================================================

        // BASIC RENDERING TO FILE
        registerTool(
          "render_to_file",
          "Render the current 3MF model to an image file with specified resolution and format",
          {{"type", "object"},
           {"properties",
            {{"output_path",
              {{"type", "string"}, {"description", "File path where to save the rendered image"}}},
             {"width",
              {{"type", "integer"}, {"description", "Image width in pixels"}, {"default", 1024}}},
             {"height",
              {{"type", "integer"}, {"description", "Image height in pixels"}, {"default", 1024}}},
             {"format",
              {{"type", "string"},
               {"enum", {"png", "jpg"}},
               {"description", "Output format"},
               {"default", "png"}}},
             {"quality",
              {{"type", "number"},
               {"minimum", 0.0},
               {"maximum", 1.0},
               {"description", "Quality setting for lossy formats"},
               {"default", 0.9}}}}},
           {"required", {"output_path"}}},
          [this](const json & params) -> json
          {
              if (!params.contains("output_path"))
              {
                  return {{"success", false}, {"error", "Missing required parameter: output_path"}};
              }

              std::string outputPath = params["output_path"];
              uint32_t width = params.value("width", 1024);
              uint32_t height = params.value("height", 1024);
              std::string format = params.value("format", "png");
              float quality = params.value("quality", 0.9f);

              bool success =
                m_application->renderToFile(outputPath, width, height, format, quality);

              if (success)
              {
                  return {{"success", true},
                          {"output_path", outputPath},
                          {"width", width},
                          {"height", height},
                          {"format", format},
                          {"quality", quality}};
              }
              else
              {
                  return {{"success", false}, {"error", m_application->getLastErrorMessage()}};
              }
          });

        // ADVANCED RENDERING WITH CAMERA CONTROL
        registerTool(
          "render_with_camera",
          "Render with full camera and lighting control for high-quality output. "
          "Camera and render parameters can be passed flat (recommended) or nested "
          "under camera_settings / render_settings for backward compatibility.",
          {{"type", "object"},
           {"properties",
            {{"output_path",
              {{"type", "string"}, {"description", "File path where to save the rendered image"}}},
             // Flat camera parameters (preferred)
             {"eye_position",
              {{"type", "array"},
               {"items", {{"type", "number"}}},
               {"minItems", 3},
               {"maxItems", 3},
               {"description", "Camera position [x, y, z]"}}},
             {"target_position",
              {{"type", "array"},
               {"items", {{"type", "number"}}},
               {"minItems", 3},
               {"maxItems", 3},
               {"description", "Look-at target [x, y, z]"}}},
             {"up_vector",
              {{"type", "array"},
               {"items", {{"type", "number"}}},
               {"minItems", 3},
               {"maxItems", 3},
               {"description", "Up direction [x, y, z] (default: [0,0,1])"}}},
             {"field_of_view",
              {{"type", "number"},
               {"minimum", 10.0},
               {"maximum", 150.0},
               {"description", "Field of view in degrees (default: 45)"}}},
             {"projection",
              {{"type", "string"},
               {"enum", {"perspective", "orthographic"}},
               {"description", "Camera projection mode (default: perspective)"}}},
             {"ortho_width_mm",
              {{"type", "number"},
               {"minimum", 0.1},
               {"description", "Orthographic view width in mm (0 = auto-fit to model bounds)"}}},
             {"ortho_height_mm",
              {{"type", "number"},
               {"minimum", 0.1},
               {"description", "Orthographic view height in mm (0 = derive from aspect ratio)"}}},
             // Flat render parameters
             {"width",
              {{"type", "integer"},
               {"minimum", 64},
               {"maximum", 8192},
               {"description", "Image width in pixels (default: 1024)"}}},
             {"height",
              {{"type", "integer"},
               {"minimum", 64},
               {"maximum", 8192},
               {"description", "Image height in pixels (default: 1024)"}}},
             {"format",
              {{"type", "string"},
               {"enum", {"png", "jpg"}},
               {"description", "Output format (default: png)"}}},
             {"quality",
              {{"type", "number"},
               {"minimum", 0.0},
               {"maximum", 1.0},
               {"description", "Quality for lossy formats (default: 0.9)"}}},
             {"background_color",
              {{"type", "array"},
               {"items", {{"type", "number"}, {"minimum", 0.0}, {"maximum", 1.0}}},
               {"minItems", 4},
               {"maxItems", 4},
               {"description", "Background color [r,g,b,a] (default: [0.2,0.2,0.2,1.0])"}}},
             {"enable_shadows",
              {{"type", "boolean"},
               {"description", "Enable shadows for presentation rendering (default: false)"}}},
             {"disable_shadows",
              {{"type", "boolean"}, {"description", "Disable shadows for clean inspection (default: true)"}}},
             {"enable_ao",
              {{"type", "boolean"},
               {"description", "Enable ambient occlusion for presentation rendering (default: false)"}}},
             {"disable_ao",
              {{"type", "boolean"}, {"description", "Disable ambient occlusion for clean inspection (default: true)"}}},
             {"enable_lighting",
              {{"type", "boolean"}, {"description", "Enable lighting (default: true)"}}},
             {"translucency",
              {{"type", "boolean"},
               {"description",
                "March through the solid and attenuate by the model's translucency channel "
                "(default: false). Only effective when the model authors that channel."}}},
             {"translucency_reference_thickness_mm",
              {{"type", "number"},
               {"minimum", 0.05},
               {"maximum", 5.0},
               {"description",
                "Wall thickness the authored translucency refers to (default: 0.4)"}}},
             {"translucency_interior_step_mm",
              {{"type", "number"},
               {"minimum", 0.01},
               {"maximum", 2.0},
               {"description", "Sample spacing while a ray travels through the solid "
                               "(default: 0.1)"}}},
             {"translucency_max_surfaces",
              {{"type", "number"},
               {"minimum", 1},
               {"maximum", 8},
               {"description", "Highest number of shaded shells per ray (default: 3)"}}},
             {"translucency_transmittance_floor",
              {{"type", "number"},
               {"minimum", 0.001},
               {"maximum", 0.5},
               {"description", "Accumulation stops below this remaining transmittance "
                               "(default: 0.01)"}}},
             {"translucency_max_interior_steps",
              {{"type", "number"},
               {"minimum", 8},
               {"maximum", 4096},
               {"description", "Guard against rays that never leave the solid (default: 512)"}}},
             {"max_ray_steps",
              {{"type", "integer"},
               {"minimum", 64},
               {"maximum", 8192},
               {"description",
                "Steps a high-quality ray may take before it is given up on (default: 4096). "
                "Raise it when deep or grazing rays come back unhit."}}},
             {"preview_max_ray_steps",
              {{"type", "integer"},
               {"minimum", 32},
               {"maximum", 8192},
               {"description",
                "Steps an interactive preview ray may take; keeps preview frames cheap "
                "(default: 800)"}}},
             {"max_travel_distance_mm",
              {{"type", "number"},
               {"minimum", 1.0},
               {"maximum", 1000000.0},
               {"description",
                "How far a primary ray may travel before it is given up on (default: 100000)"}}},
             {"ao_taps",
              {{"type", "integer"},
               {"minimum", 2},
               {"maximum", 16},
               {"description",
                "Surface samples the ambient-occlusion term takes along the normal (default: 8). "
                "More taps resolve narrow cavities; too few makes the sample radii visible as "
                "concentric contour bands."}}},
             {"ao_start_distance_mm",
              {{"type", "number"},
               {"minimum", 0.0},
               {"maximum", 1.0},
               {"description", "Offset of the innermost ambient-occlusion tap (default: 0.01)"}}},
             {"ao_tap_spacing_mm",
              {{"type", "number"},
               {"minimum", 0.005},
               {"maximum", 0.5},
               {"description",
                "Distance between consecutive ambient-occlusion taps (default: 0.03). "
                "Wider spacing reaches further into concavities."}}},
             {"ao_intensity",
              {{"type", "number"},
               {"minimum", 0.0},
               {"maximum", 10.0},
               {"description",
                "How strongly accumulated occlusion darkens the surface (default: 3.0); "
                "0 removes the effect."}}},
             {"shadow_taps",
              {{"type", "integer"},
               {"minimum", 4},
               {"maximum", 64},
               {"description",
                "Distance samples the soft-shadow march takes toward the light (default: 32). "
                "More taps give a smoother penumbra but cost more per pixel."}}},
             {"shadow_softness_mm",
              {{"type", "number"},
               {"minimum", 0.5},
               {"maximum", 32.0},
               {"description",
                "Penumbra softness w of the adaptive shadow march (default: 16.0). iq's k in "
                "https://iquilezles.org/articles/rmshadows/ : the world-space width of the shadow "
                "transition. Larger values give softer shadows, smaller values sharper ones."}}},
             {"shadow_exit_threshold",
              {{"type", "number"},
               {"minimum", 0.0001},
               {"maximum", 0.1},
               {"description",
                "Result below which the march stops because the point is fully shadowed "
                "(default: 0.005). Raising it censors noise early and speeds the march up."}}},
             {"field_slice_thickness_mm",
              {{"type", "number"},
               {"minimum", 0.05},
               {"maximum", 20.0},
               {"description",
                "Thickness of the slab the distance-field overlay colours at the slice height "
                "(default: 1.0)."}}},
             {"field_stack_height_mm",
              {{"type", "number"},
               {"minimum", 0.2},
               {"maximum", 100.0},
               {"description",
                "Vertical distance between repeated print-stack slices (default: 2.5). "
                "Match it to the layer height to preview a real print."}}},
             {"field_stack_thickness_mm",
              {{"type", "number"},
               {"minimum", 0.05},
               {"maximum", 20.0},
               {"description",
                "Thickness of one repeated print-stack slice (default: 0.5); keep it below the "
                "spacing so the ghosts stay separate."}}},
             {"show_field",
              {{"type", "boolean"},
               {"description",
                "Draw the distance-field overlay slab at the slice height (default: true)"}}},
             {"show_stack",
              {{"type", "boolean"},
               {"description",
                "Draw the repeated print-stack overlay (default: true)"}}},
             // Legacy nested objects (backward compatible)
             {"camera_settings",
              {{"type", "object"}, {"description", "Legacy nested camera parameters"}}},
             {"render_settings",
              {{"type", "object"}, {"description", "Legacy nested render parameters"}}}}},
           {"required", {"output_path"}}},
          [this](const json & params) -> json
          {
              if (!params.contains("output_path"))
              {
                  return {{"success", false}, {"error", "Missing required parameter: output_path"}};
              }

              std::string outputPath = params["output_path"];

              // Build camera_settings: flat params take precedence over nested object
              json cameraSettings = params.value("camera_settings", json::object());
              for (auto const & key :
                   {"eye_position", "target_position", "up_vector", "field_of_view", "projection"})
              {
                  if (params.contains(key))
                  {
                      cameraSettings[key] = params[key];
                  }
              }

              if (!cameraSettings.contains("eye_position") ||
                  !cameraSettings.contains("target_position"))
              {
                  return {{"success", false},
                          {"error",
                           "Missing required camera parameters: eye_position and target_position"}};
              }

              // Build render_settings: flat params take precedence over nested object
              json renderSettings = params.value("render_settings", json::object());
              for (auto const & key : {"width",
                                       "height",
                                       "format",
                                       "quality",
                                       "background_color",
                                       "enable_shadows",
                                       "disable_shadows",
                                       "enable_ao",
                                       "disable_ao",
                                       "ortho_width_mm",
                                       "ortho_height_mm",
                                       "enable_lighting",
                                       "translucency",
                                       "translucency_reference_thickness_mm",
                                       "translucency_interior_step_mm",
                                       "translucency_max_surfaces",
                                       "translucency_transmittance_floor",
                                       "translucency_max_interior_steps",
                                       "max_ray_steps",
                                       "preview_max_ray_steps",
                                       "max_travel_distance_mm",
                                       "ao_taps",
                                       "ao_start_distance_mm",
                                       "ao_tap_spacing_mm",
                                       "ao_intensity",
                                       "shadow_taps",
                                       "shadow_softness_mm",
                                       "shadow_exit_threshold",
                                       "field_slice_thickness_mm",
                                       "field_stack_height_mm",
                                       "field_stack_thickness_mm",
                                       "show_field",
                                       "show_stack"})
              {
                  if (params.contains(key))
                  {
                      renderSettings[key] = params[key];
                  }
              }

              bool success =
                m_application->renderWithCamera(outputPath, cameraSettings, renderSettings);

              if (success)
              {
                  // Attempt to inline the rendered image as base64 for immediate preview
                  std::string mime = guessMimeTypeFromPath(outputPath);
                  auto bytes = readFileBinary(outputPath);
                  json result = {{"success", true},
                                 {"output_path", outputPath},
                                 {"camera_settings", cameraSettings},
                                 {"render_settings", renderSettings}};
                  if (!bytes.empty())
                  {
                      std::string b64 = base64Encode(bytes);
                      result["image_mime_type"] = mime;
                      result["image_base64"] = b64; // raw base64 without prefix
                      result["image_data_url"] = std::string("data:") + mime + ";base64," + b64;
                      result["image_bytes"] = static_cast<uint32_t>(bytes.size());
                  }
                  else
                  {
                      result["warning"] = "Rendered file could not be read for inlining";
                  }
                  return result;
              }
              else
              {
                  return {{"success", false}, {"error", m_application->getLastErrorMessage()}};
              }
          });

        registerTool(
          "render_plane_intersection",
          "Render an orthographic plane intersection view (axis-aligned preset 'xy'/'xz'/'yz' "
          "with optional offset_mm, or arbitrary origin_mm + normal) as either a 2D SDF "
          "distance field or a shaded cross-section, with mm scale bar, coordinate grid, and "
          "scale metadata.",
          {{"type", "object"},
           {"properties",
            {{"output_path",
              {{"type", "string"}, {"description", "File path where to save the PNG image"}}},
             {"preset",
              {{"type", "string"},
               {"enum", {"xy", "xz", "yz"}},
               {"description", "Axis-aligned plane preset (omit for arbitrary origin_mm + normal)"}}},
             {"offset_mm",
              {{"type", "number"},
               {"description", "Plane offset along preset normal axis in mm (defaults to model center)"}}},
             {"origin_mm",
              {{"type", "array"},
               {"items", {{"type", "number"}}},
               {"minItems", 3},
               {"maxItems", 3},
               {"description", "Plane origin [x, y, z] in mm for arbitrary planes"}}},
             {"normal",
              {{"type", "array"},
               {"items", {{"type", "number"}}},
               {"minItems", 3},
               {"maxItems", 3},
               {"description", "Plane normal [nx, ny, nz] for arbitrary planes"}}},
             {"mode",
              {{"type", "string"},
               {"enum", {"distance_field", "shaded"}},
               {"description", "Rendering mode: 'distance_field' (default) or 'shaded'"}}},
             {"width",
              {{"type", "integer"},
               {"minimum", 64},
               {"maximum", 2048},
               {"description", "Image width in pixels (default: 512)"}}},
             {"height",
              {{"type", "integer"},
               {"minimum", 64},
               {"maximum", 2048},
               {"description", "Image height in pixels (default: 512)"}}},
             {"span_mm",
              {{"type", "number"},
               {"minimum", 0.0},
               {"description", "View width in mm (0 = auto-fit to model bounds)"}}},
             {"grid_spacing_mm",
              {{"type", "number"},
               {"minimum", 0.0},
               {"description", "Coordinate grid spacing in mm (default: 10, 0 = off)"}}},
             {"draw_scale_bar",
              {{"type", "boolean"},
               {"description", "Overlay mm scale bar and XYZ axis triad (default: true)"}}}}},
           {"required", {"output_path"}}},
          [this](const json & params) -> json
          {
              if (!params.contains("output_path"))
              {
                  return {{"success", false}, {"error", "Missing required parameter: output_path"}};
              }
              std::string const outputPath = params["output_path"];
              json result = m_application->renderPlaneIntersection(outputPath, params);
              if (result.value("success", false))
              {
                  auto bytes = readFileBinary(outputPath);
                  if (!bytes.empty())
                  {
                      std::string const b64 = base64Encode(bytes);
                      result["image_mime_type"] = "image/png";
                      result["image_base64"] = b64;
                      result["image_data_url"] = "data:image/png;base64," + b64;
                      result["image_bytes"] = static_cast<uint32_t>(bytes.size());
                  }
              }
              return result;
          });

        // THUMBNAIL GENERATION
        registerTool(
          "generate_thumbnail",
          "Generate a thumbnail image of the current model for preview purposes",
          {{"type", "object"},
           {"properties",
            {{"output_path",
              {{"type", "string"}, {"description", "File path where to save the thumbnail"}}},
             {"size",
              {{"type", "integer"},
               {"minimum", 64},
               {"maximum", 1024},
               {"description", "Thumbnail size in pixels (square)"},
               {"default", 256}}}}},
           {"required", {"output_path"}}},
          [this](const json & params) -> json
          {
              if (!params.contains("output_path"))
              {
                  return {{"success", false}, {"error", "Missing required parameter: output_path"}};
              }

              std::string outputPath = params["output_path"];
              uint32_t size = params.value("size", 256);

              // Optional: minimal probe to ensure application is accessible in headless mode
              // Avoid invoking methods that alter mock expectations
              (void) m_application;

              bool success = m_application->generateThumbnail(outputPath, size);

              if (success)
              {
                  // Attempt to inline the generated thumbnail as base64 for immediate preview
                  std::string mime = guessMimeTypeFromPath(outputPath);
                  auto bytes = readFileBinary(outputPath);
                  json result = {{"success", true}, {"output_path", outputPath}, {"size", size}};
                  if (!bytes.empty())
                  {
                      std::string b64 = base64Encode(bytes);
                      result["image_mime_type"] = mime;
                      result["image_base64"] = b64; // raw base64 without prefix
                      result["image_data_url"] = std::string("data:") + mime + ";base64," + b64;
                      result["image_bytes"] = static_cast<uint32_t>(bytes.size());
                  }
                  else
                  {
                      result["warning"] = "Thumbnail file could not be read for inlining";
                  }
                  return result;
              }
              else
              {
                  // Retrieve error message exactly once to satisfy strict mock expectations
                  std::string err = m_application->getLastErrorMessage();
                  return {{"success", false}, {"error", err}};
              }
          });

        // OPTIMAL CAMERA POSITION
        registerTool(
          "get_optimal_camera_position",
          "Get suggested camera settings for the best view of the current model",
          {{"type", "object"}, {"properties", json::object()}, {"required", json::array()}},
          [this](const json & params) -> json
          {
              auto result = m_application->getOptimalCameraPosition();
              bool ok = !(result.contains("error") && !result["error"].is_null());
              json out = {{"success", ok}, {"camera_settings", result}};
              if (!ok)
              {
                  out["error"] = result["error"]; // surface error at top-level too
              }
              return out;
          });

        // MODEL BOUNDING BOX
        registerTool(
          "get_model_bounding_box",
          "Get the axis-aligned bounding box of the whole 3MF model; auto-updates if needed",
          {{"type", "object"}, {"properties", json::object()}, {"required", json::array()}},
          [this](const json & params) -> json
          {
              (void) params;
              if (!m_application)
              {
                  return {{"success", false}, {"error", "No application available"}};
              }
              return m_application->getModelBoundingBox();
          });

        // REMOVE UNUSED RESOURCES
        registerTool(
          "remove_unused_resources",
          "Remove all unused 3MF resources from the current document (non-interactive)",
          {{"type", "object"}, {"properties", json::object()}, {"required", json::array()}},
          [this](const json & params) -> json
          {
              (void) params;
              if (!m_application)
              {
                  return {{"success", false}, {"error", "No application available"}};
              }
              return m_application->removeUnusedResources();
          });

        // ===================================================================
        // LIBRARY TOOLS
        // Browse, create, import, export, and delete library entries
        // ===================================================================

        // LIST LIBRARY
        registerTool(
          "list_library",
          "List all library categories and their entries. Returns category names, entry "
          "names, descriptions, and tagged function IDs. Scans both shipped and user "
          "library directories. Supports optional keyword search by name, description, or tags.",
          {{"type", "object"},
           {"properties",
            {{"category",
              {{"type", "string"},
               {"description",
                "Optional: filter to a specific category (subdirectory name). "
                "If omitted, lists all categories."}}},
             {"query",
              {{"type", "string"},
               {"description",
                "Optional: case-insensitive substring to filter entries by name, "
                "description, or tags. Returns empty list (not error) when no matches."}}}}},
           {"required", json::array()}},
          [this](const json & params) -> json
          {
              if (!m_application)
              {
                  return {{"success", false}, {"error", "No application available"}};
              }
              std::string category = params.value("category", "");
              std::string query = params.value("query", "");
              return m_application->listLibrary(category, query);
          });

        // GET LIBRARY ENTRY INFO
        registerTool(
          "get_library_entry_info",
          "Get detailed information about a specific library entry, including function list "
          "with names, types, and input/output parameter signatures. Does NOT open the file "
          "as the active document.",
          {{"type", "object"},
           {"properties",
            {{"category",
              {{"type", "string"},
               {"description", "Library category (subdirectory name)"}}},
             {"name",
              {{"type", "string"},
               {"description", "Entry name (filename without .3mf extension)"}}}}},
           {"required", {"category", "name"}}},
          [this](const json & params) -> json
          {
              if (!m_application)
              {
                  return {{"success", false}, {"error", "No application available"}};
              }
              if (!params.contains("category") || !params.contains("name"))
              {
                  return {{"success", false},
                          {"error", "Missing required parameters: category and name"},
                          {"usage_example",
                           {{"category", "primitives"}, {"name", "sphere"}}}};
              }
              std::string category = params["category"];
              std::string name = params["name"];
              return m_application->getLibraryEntryInfo(category, name);
          });

        // CREATE LIBRARY ENTRY
        registerTool(
          "create_library_entry",
          "Create a new library entry with quality validation. Requires a full program "
          "snippet (same format as set_program_snippet) that includes a main function "
          "demonstrating the library function. The tool creates a document from the "
          "template, applies the program, validates the bounding box, renders a "
          "thumbnail, and exports the entry with the full scaffold. This ensures every "
          "library entry has a working demo, a valid bounding box, and a thumbnail.",
          {{"type", "object"},
           {"properties",
            {{"name",
              {{"type", "string"},
               {"description",
                "Entry name (will be used as filename, alphanumeric + hyphens + "
                "underscores)"}}},
             {"category",
              {{"type", "string"},
               {"description",
                "Library category (subdirectory name, created if needed)"}}},
             {"program_snippet",
              {{"type", "string"},
               {"description",
                "Full program listing in set_program_snippet format. MUST include "
                "the library function AND a main function that demonstrates it. "
                "IMPORTANT: main MUST use named-output syntax '(float shape)' not 'float'. "
                "Example:\n"
                "// Function: my_shape (ID: 1)\n"
                "float my_shape_1(vec3 pos, float radius) {\n"
                "  return length(pos) - radius;\n"
                "}\n\n"
                "// Function: main (ID: 3) [root]\n"
                "(float shape) main_3(vec3 pos) {\n"
                "  shape = my_shape_1(pos, 10.0);\n"
                "}"}}},
             {"function_id",
              {{"type", "integer"},
               {"description",
                "Resource ID of the function to tag as the library function "
                "(not main). This is the function that will be importable."}}},
             {"description",
              {{"type", "string"},
               {"description", "Human-readable description of the library function"}}},
             {"tags",
              {{"type", "array"},
               {"description", "Optional keyword tags for searchability"},
               {"items", {{"type", "string"}}}}},
             {"overwrite",
              {{"type", "boolean"},
               {"description",
                "If true, overwrite an existing entry with the same name. "
                "Default: false."},
               {"default", false}}}}},
           {"required", {"name", "category", "program_snippet", "function_id", "description"}}},
          [this](const json & params) -> json
          {
              if (!m_application)
              {
                  return {{"success", false}, {"error", "No application available"}};
              }

              auto missing = std::vector<std::string>{};
              for (auto const & key :
                   {"name", "category", "program_snippet", "function_id", "description"})
              {
                  if (!params.contains(key))
                  {
                      missing.emplace_back(key);
                  }
              }

              if (!missing.empty())
              {
                  std::string missingList;
                  for (size_t i = 0; i < missing.size(); ++i)
                  {
                      if (i > 0)
                      {
                          missingList += ", ";
                      }
                      missingList += missing[i];
                  }
                  return {{"success", false},
                          {"error", "Missing required parameters: " + missingList},
                          {"usage_example",
                           {{"name", "my-shape"},
                            {"category", "primitives"},
                            {"program_snippet",
                             "// Function: my_shape (ID: 1)\n"
                             "float my_shape_1(vec3 pos, float radius) {\n"
                             "  return length(pos) - radius;\n"
                             "}\n\n"
                             "// Function: main (ID: 3) [root]\n"
                             "(float shape) main_3(vec3 pos) {\n"
                             "  shape = my_shape_1(pos, 10.0);\n"
                             "}"},
                            {"function_id", 1},
                            {"description", "A parametric sphere"}}}};
              }

              std::string name = params["name"];
              std::string category = params["category"];
              std::string programSnippet = params["program_snippet"];
              uint32_t functionId = params["function_id"].get<uint32_t>();
              std::string description = params["description"];
              bool overwrite = params.value("overwrite", false);

              std::vector<std::string> tags;
              if (params.contains("tags") && params["tags"].is_array())
              {
                  for (auto const & t : params["tags"])
                  {
                      tags.push_back(t.get<std::string>());
                  }
              }

              return m_application->createLibraryEntry(
                name, category, programSnippet, functionId, description, tags, overwrite);
          });

        // EXPORT TO LIBRARY
        registerTool(
          "export_to_library",
          "Export a function from the current document to the library. The function and "
          "all its transitive dependencies are exported as a library entry with proper "
          "metadata. The current document is preserved. Use keep_scaffold=true to "
          "preserve the full document structure (build items, levelset, mesh, main) so "
          "the entry renders standalone like shipped library primitives.",
          {{"type", "object"},
           {"properties",
            {{"function_id",
              {{"type", "integer"},
               {"description",
                "ModelResourceID of the function to export (from get_3mf_structure)"}}},
             {"category",
              {{"type", "string"},
               {"description",
                "Library category (subdirectory name, created if needed)"}}},
             {"name",
              {{"type", "string"},
               {"description", "Entry name (filename without .3mf extension)"}}},
             {"description",
              {{"type", "string"}, {"description", "Human-readable description"}}},
             {"overwrite",
              {{"type", "boolean"},
               {"description",
                "If true, overwrite an existing entry. Default: false."},
               {"default", false}}},
             {"keep_scaffold",
              {{"type", "boolean"},
               {"description",
                "If true, keep the full document scaffold (build items, levelset, mesh, "
                "main function) so the entry renders standalone. Default: false."},
               {"default", false}}}}},
           {"required", {"function_id", "category", "name", "description"}}},
          [this](const json & params) -> json
          {
              if (!m_application)
              {
                  return {{"success", false}, {"error", "No application available"}};
              }
              if (!params.contains("function_id") || !params.contains("category") ||
                  !params.contains("name") || !params.contains("description"))
              {
                  return {{"success", false},
                          {"error",
                           "Missing required parameters: function_id, category, name, "
                           "description"},
                          {"usage_example",
                           {{"function_id", 5},
                            {"category", "primitives"},
                            {"name", "my-sphere"},
                            {"description", "Sphere with radius 5"},
                            {"keep_scaffold", true}}}};
              }
              uint32_t functionId = params["function_id"];
              std::string category = params["category"];
              std::string name = params["name"];
              std::string description = params["description"];
              bool overwrite = params.value("overwrite", false);
              bool keepScaffold = params.value("keep_scaffold", false);
              return m_application->exportToLibrary(
                functionId, category, name, description, overwrite, keepScaffold);
          });

        // IMPORT LIBRARY ENTRY
        registerTool(
          "import_library_entry",
          "Import a library entry's tagged functions (and their dependencies) into the "
          "current document. The imported functions can then be used via "
          "create_function_from_snippet or set_function_snippet. Requires an active document.",
          {{"type", "object"},
           {"properties",
            {{"category",
              {{"type", "string"},
               {"description", "Library category (subdirectory name)"}}},
             {"name",
              {{"type", "string"},
               {"description", "Entry name (filename without .3mf extension)"}}}}},
           {"required", {"category", "name"}}},
          [this](const json & params) -> json
          {
              if (!m_application)
              {
                  return {{"success", false}, {"error", "No application available"}};
              }
              if (!params.contains("category") || !params.contains("name"))
              {
                  return {{"success", false},
                          {"error", "Missing required parameters: category and name"},
                          {"usage_example",
                           {{"category", "primitives"}, {"name", "sphere"}}}};
              }
              std::string category = params["category"];
              std::string name = params["name"];
              return m_application->importLibraryEntry(category, name);
          });

        // DELETE LIBRARY ENTRY (soft-delete to bin)
        registerTool(
          "delete_library_entry",
          "Soft-delete a library entry by moving it to the bin (.bin/ directory). "
          "The entry can be restored later with restore_bin_entry. "
          "Cannot delete shipped (read-only) library entries.",
          {{"type", "object"},
           {"properties",
            {{"category",
              {{"type", "string"},
               {"description", "Library category (subdirectory name)"}}},
             {"name",
              {{"type", "string"},
               {"description", "Entry name (filename without .3mf extension)"}}}}},
           {"required", {"category", "name"}}},
          [this](const json & params) -> json
          {
              if (!m_application)
              {
                  return {{"success", false}, {"error", "No application available"}};
              }
              if (!params.contains("category") || !params.contains("name"))
              {
                  return {{"success", false},
                          {"error", "Missing required parameters: category and name"},
                          {"usage_example",
                           {{"category", "primitives"}, {"name", "my-sphere"}}}};
              }
              std::string category = params["category"];
              std::string name = params["name"];
              return m_application->deleteLibraryEntry(category, name);
          });

        // BROWSE BIN
        registerTool(
          "browse_bin",
          "List all soft-deleted library entries in the bin, optionally filtered by category.",
          {{"type", "object"},
           {"properties",
            {{"category",
              {{"type", "string"},
               {"description",
                "Optional category filter. Omit to list all categories."}}}}},
           {"required", json::array()}},
          [this](json const & params) -> json
          {
              if (!m_application)
              {
                  return {{"success", false}, {"error", "No application available"}};
              }
              std::string category;
              if (params.contains("category"))
              {
                  category = params["category"];
              }
              return m_application->browseBin(category);
          });

        // RESTORE BIN ENTRY
        registerTool(
          "restore_bin_entry",
          "Restore a previously deleted library entry from the bin back to the user library. "
          "If a name conflict exists, a numeric suffix is appended automatically.",
          {{"type", "object"},
           {"properties",
            {{"category",
              {{"type", "string"},
               {"description", "Bin category (subdirectory name)"}}},
             {"name",
              {{"type", "string"},
               {"description", "Entry name (filename without .3mf extension)"}}}}},
           {"required", {"category", "name"}}},
          [this](json const & params) -> json
          {
              if (!m_application)
              {
                  return {{"success", false}, {"error", "No application available"}};
              }
              if (!params.contains("category") || !params.contains("name"))
              {
                  return {{"success", false},
                          {"error", "Missing required parameters: category and name"},
                          {"usage_example",
                           {{"category", "primitives"}, {"name", "my-sphere"}}}};
              }
              std::string category = params["category"];
              std::string name = params["name"];
              return m_application->restoreBinEntry(category, name);
          });

        // DELETE BIN ENTRY (permanent)
        registerTool(
          "delete_bin_entry",
          "Permanently delete a single entry from the bin. This is irreversible.",
          {{"type", "object"},
           {"properties",
            {{"category",
              {{"type", "string"},
               {"description", "Bin category (subdirectory name)"}}},
             {"name",
              {{"type", "string"},
               {"description", "Entry name (filename without .3mf extension)"}}}}},
           {"required", {"category", "name"}}},
          [this](json const & params) -> json
          {
              if (!m_application)
              {
                  return {{"success", false}, {"error", "No application available"}};
              }
              if (!params.contains("category") || !params.contains("name"))
              {
                  return {{"success", false},
                          {"error", "Missing required parameters: category and name"},
                          {"usage_example",
                           {{"category", "primitives"}, {"name", "my-sphere"}}}};
              }
              std::string category = params["category"];
              std::string name = params["name"];
              return m_application->deleteBinEntry(category, name);
          });

        // EMPTY BIN (permanent, all entries)
        registerTool(
          "empty_bin",
          "Permanently delete all entries from the bin. This is irreversible.",
          {{"type", "object"},
           {"properties", json::object()},
           {"required", json::array()}},
          [this](json const & /*params*/) -> json
          {
              if (!m_application)
              {
                  return {{"success", false}, {"error", "No application available"}};
              }
              return m_application->emptyBin();
          });

        // SET LIBRARY METADATA
        registerTool(
          "set_library_metadata",
          "Stamp library metadata (tagged function IDs, description, and tags) onto the "
          "current document or an existing library entry. When 'category' and 'name' are "
          "provided, updates the library entry file directly without affecting the current "
          "document. Otherwise, updates the current document's 3MF model.",
          {{"type", "object"},
           {"properties",
            {{"function_ids",
              {{"type", "array"},
               {"items", {{"type", "integer"}}},
               {"description",
                "Array of ModelResourceIDs of the tagged (importable) functions"}}},
             {"description",
              {{"type", "string"},
               {"description",
                "Human-readable description of the library entry"}}},
             {"tags",
              {{"type", "array"},
               {"items", {{"type", "string"}}},
               {"description",
                "Optional keyword tags for searchability (e.g. [\"gear\", \"mechanical\"])"}}},
             {"category",
              {{"type", "string"},
               {"description",
                "Optional library category to target an existing entry (e.g. \"primitives\")"}}},
             {"name",
              {{"type", "string"},
               {"description",
                "Optional entry name to target an existing library entry (e.g. \"sphere\")"}}}}},
           {"required", {"function_ids", "description"}}},
          [this](json const & params) -> json
          {
              if (!m_application)
              {
                  return {{"success", false}, {"error", "No application available"}};
              }
              if (!params.contains("function_ids") || !params.contains("description"))
              {
                  return {{"success", false},
                          {"error",
                           "Missing required parameters: function_ids and description"},
                          {"usage_example",
                           {{"function_ids", {5}},
                            {"description", "My library entry"},
                            {"tags", {"sdf", "primitive"}}}}};
              }
              auto functionIds =
                params["function_ids"].get<std::vector<uint32_t>>();
              std::string description = params["description"];
              std::vector<std::string> tags;
              if (params.contains("tags") && params["tags"].is_array())
              {
                  tags = params["tags"].get<std::vector<std::string>>();
              }
              std::string category;
              if (params.contains("category") && params["category"].is_string())
              {
                  category = params["category"].get<std::string>();
              }
              std::string name;
              if (params.contains("name") && params["name"].is_string())
              {
                  name = params["name"].get<std::string>();
              }
              return m_application->setLibraryMetadata(
                functionIds, description, tags, category, name);
          });

        // CHANGE NOTIFICATIONS
        registerTool(
          "get_changes_since",
          "Return a structured log of document changes (function additions, modifications, "
          "removals) since a given ISO-8601 timestamp. Enables agents to detect user-driven "
          "edits and avoid overwriting them. Returns an empty list when no changes occurred.",
          {{"type", "object"},
           {"properties",
            {{"since",
              {{"type", "string"},
               {"description",
                "ISO-8601 UTC timestamp (e.g. '2026-03-17T10:00:00Z'). Only changes made after "
                "this timestamp are returned."}}}}},
           {"required", json::array({"since"})}},
          [this](json const & params) -> json
          {
              auto const & since = params["since"].get<std::string>();
              return m_application->getChangesSince(since);
          });

#ifdef ENABLE_UI_TESTING
        // UI TESTING TOOLS
        registerTool(
          "ui_click",
          "Perform a UI click on the specified ImGui test engine path",
          {{"type", "object"},
           {"properties",
            {{"path",
              {{"type", "string"},
               {"description", "The ImGui test path (e.g., '//MainWindow/File/Open')"}}}}},
           {"required", json::array({"path"})}},
          [this](const json & params) -> json
          {
              if (!params.contains("path"))
              {
                  return {{"success", false}, {"error", "Missing required parameter: path"}};
              }
              std::string path = params["path"];
              bool success = m_application->uiClick(path);
              return {{"success", success},
                      {"message", success ? "Click queued successfully" : "Failed to queue click"}};
          });

        registerTool(
          "capture_screenshot",
          "Capture a screenshot of the current UI. If output_path is provided, it saves to disk. Otherwise it returns the image directly as base64 in the MCP response.",
          {{"type", "object"},
           {"properties",
            {{"output_path",
              {{"type", "string"},
               {"description", "Optional. The file path where the screenshot will be saved."}}}}}},
          [this](const json & params) -> json
          {
              std::string outputPath;
              bool returnDirectly = false;
              if (params.contains("output_path"))
              {
                  outputPath = params["output_path"];
              }
              else
              {
                  auto tmpDir = std::filesystem::temp_directory_path();
                  outputPath = (tmpDir / "gladius_mcp_screenshot_tmp.png").string();
                  returnDirectly = true;
              }
              
              bool success = m_application->captureUIScreenshot(outputPath);
              if (!success) {
                  return {{"isError", true}, {"content", {{{"type", "text"}, {"text", "Failed to capture screenshot"}}}}};
              }

              if (returnDirectly)
              {
                  auto bytes = readFileBinary(outputPath);
                  std::remove(outputPath.c_str());
                  if (!bytes.empty())
                  {
                      std::string b64 = base64Encode(bytes);
                      return {{"content", {
                          {{"type", "image"}, {"data", b64}, {"mimeType", "image/png"}}
                      }}};
                  }
                  return {{"isError", true}, {"content", {{{"type", "text"}, {"text", "Screenshot captured but failed to read"}}}}};
              }

              return {{"content", {{{"type", "text"}, {"text", "Screenshot captured successfully to " + outputPath}}}}};
          });

        registerTool(
          "ui_dump_windows",
          "Dump all ImGui window names",
          {{"type", "object"}, {"properties", json::object()}},
          [this](const json &) -> json
          {
              std::vector<std::string> windows;
              ImGuiContext* ctx = ImGui::GetCurrentContext();
              if (ctx)
              {
                  for(int i = 0; i < ctx->Windows.Size; i++)
                  {
                      if (ctx->Windows[i]->Name != nullptr)
                        windows.push_back(ctx->Windows[i]->Name);
                  }
              }
              return {{"success", true}, {"windows", windows}};
          });

        registerTool(
          "ui_dump_items",
          "Dump all interactable elements within a specific UI path. If path is empty, dumps from root.",
          {{"type", "object"},
           {"properties",
            {{"path",
              {{"type", "string"},
               {"description", "The ImGui test path (e.g., '//Model Editor') or empty string"}}}}}},
          [this](const json & params) -> json
          {
              std::string path = "";
              if (params.contains("path") && params["path"].is_string())
              {
                  path = params["path"].get<std::string>();
              }
              std::vector<std::string> items = m_application->uiDumpItems(path);
              return {{"success", true}, {"items", items}};
          });

#endif
    }

    void MCPServer::runStdioLoop()
    {
        while (m_running)
        {
            std::string firstLine;
            if (!std::getline(std::cin, firstLine))
            {
                break;
            }

            if (!firstLine.empty() && firstLine.back() == '\r')
            {
                firstLine.pop_back();
            }
            if (firstLine.empty())
            {
                continue;
            }

            auto firstNonWhitespace = firstLine.find_first_not_of(" \t");
            auto const colon = firstLine.find(':', firstNonWhitespace);
            std::string headerName;
            if (firstNonWhitespace != std::string::npos && colon != std::string::npos)
            {
                headerName = firstLine.substr(firstNonWhitespace, colon - firstNonWhitespace);
                for (char & character : headerName)
                {
                    character = static_cast<char>(std::tolower(static_cast<unsigned char>(character)));
                }
            }
            if (headerName == "content-length")
            {
                std::size_t contentLength = 0;
                std::string lengthText = firstLine.substr(colon + 1);
                auto trim = [](std::string value)
                {
                    auto const first = value.find_first_not_of(" \t");
                    if (first == std::string::npos)
                    {
                        return std::string{};
                    }
                    auto const last = value.find_last_not_of(" \t");
                    return value.substr(first, last - first + 1);
                };
                lengthText = trim(lengthText);

                bool validLength = !lengthText.empty();
                for (char const character : lengthText)
                {
                    if (character < '0' || character > '9')
                    {
                        validLength = false;
                        break;
                    }
                }
                if (validLength)
                {
                    try
                    {
                        auto const parsedLength = std::stoull(lengthText);
                                                if (parsedLength > std::numeric_limits<std::size_t>::max() ||
                                                        parsedLength >
                                                            static_cast<unsigned long long>(
                                                                std::numeric_limits<std::streamsize>::max()))
                        {
                            validLength = false;
                        }
                        else
                        {
                            contentLength = static_cast<std::size_t>(parsedLength);
                        }
                    }
                    catch (const std::exception &)
                    {
                        validLength = false;
                    }
                }

                bool headerTerminated = false;
                std::string headerLine;
                while (validLength && std::getline(std::cin, headerLine))
                {
                    if (!headerLine.empty() && headerLine.back() == '\r')
                    {
                        headerLine.pop_back();
                    }
                    if (headerLine.empty())
                    {
                        headerTerminated = true;
                        break;
                    }
                }

                if (!validLength || !headerTerminated)
                {
                    sendStdioResponse(
                      createErrorResponse(nullptr, -32700, "Invalid Content-Length framing"),
                      StdioFraming::ContentLength);
                    break;
                }

                std::string message(contentLength, '\0');
                std::cin.read(message.data(), static_cast<std::streamsize>(contentLength));
                if (std::cin.gcount() != static_cast<std::streamsize>(contentLength))
                {
                    sendStdioResponse(
                      createErrorResponse(nullptr, -32700, "Incomplete Content-Length message"),
                      StdioFraming::ContentLength);
                    break;
                }

                handleStdioMessage(message, StdioFraming::ContentLength);
            }
            else
            {
                handleStdioMessage(firstLine, StdioFraming::NewlineDelimited);
            }
        }

        // EOF is a normal termination condition for a stdio server. Publishing it
        // lets the owning headless application leave its supervisory loop.
        m_running = false;
    }

    void MCPServer::handleStdioMessage(const std::string & message, StdioFraming framing)
    {
        try
        {
            json request = json::parse(message);
            json response = processJSONRPCRequest(request);
            sendStdioResponse(response, framing);
        }
        catch (const json::parse_error & e)
        {
            json errorResponse =
              createErrorResponse(0, -32700, "Parse error: " + std::string(e.what()));
            sendStdioResponse(errorResponse, framing);
        }
        catch (const std::exception & e)
        {
            json errorResponse =
              createErrorResponse(0, -32603, "Internal error: " + std::string(e.what()));
            sendStdioResponse(errorResponse, framing);
        }
    }

    void MCPServer::sendStdioResponse(const nlohmann::json & response, StdioFraming framing)
    {
        std::string const body = response.dump();
        if (framing == StdioFraming::ContentLength)
        {
            std::cout << "Content-Length: " << body.size() << "\r\n\r\n" << body;
        }
        else
        {
            std::cout << body << '\n';
        }
        std::cout.flush();
    }

    nlohmann::json MCPServer::processJSONRPCRequest(const nlohmann::json & request)
    {
        // Check for required fields
        if (!request.contains("jsonrpc") || request["jsonrpc"] != "2.0")
        {
            return createErrorResponse(
              json(nullptr), -32600, "Invalid Request - missing or invalid jsonrpc");
        }

        if (!request.contains("method"))
        {
            return createErrorResponse(json(nullptr), -32600, "Invalid Request - missing method");
        }

        std::string method = request["method"];
        auto id = request.contains("id") ? request["id"] : json(nullptr);

        if (method == "initialize")
        {
            return handleInitialize(request);
        }
        else if (method == "tools/list")
        {
            return handleListTools(request);
        }
        else if (method == "tools/call")
        {
            return handleCallTool(request);
        }
        else
        {
            return createErrorResponse(id, -32601, "Method not found: " + method);
        }
    }

} // namespace gladius::mcp
