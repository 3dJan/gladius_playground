#include "agent/CredentialStore.h"
#include "agent/providers/ModelDiscovery.h"
#include "agent/providers/ProviderError.h"
#include "agent/providers/ProviderProfile.h"

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

namespace gladius::agent::tests
{
    namespace
    {
        constexpr char const * kSecret = "SUPER_SECRET_TEST_API_KEY_123456789";

        class CapturingHttpTransport final : public IHttpTransport
        {
          public:
            HttpRequest lastRequest;
            HttpResponse nextResponse{200, R"({"data":[]})", "", false};

            HttpResponse getJson(HttpRequest const & request,
                                 io::CancellationToken const &) override
            {
                lastRequest = request;
                return nextResponse;
            }

            HttpResponse postJson(HttpRequest const & request,
                                  io::CancellationToken const &) override
            {
                lastRequest = request;
                return nextResponse;
            }

            HttpResponse postSse(HttpRequest const & request,
                                 SseEventCallback,
                                 io::CancellationToken const &) override
            {
                lastRequest = request;
                return nextResponse;
            }

            [[nodiscard]] bool sendsAuthorization(std::string const & secret) const
            {
                return std::any_of(lastRequest.headers.begin(),
                                   lastRequest.headers.end(),
                                   [&](std::string const & header) {
                                       return header.find(secret) != std::string::npos;
                                   });
            }
        };

        [[nodiscard]] bool containsSecret(nlohmann::json const & node)
        {
            if (node.is_string())
            {
                return node.get<std::string>().find(kSecret) != std::string::npos;
            }
            if (node.is_object())
            {
                return std::any_of(node.begin(), node.end(), [](auto const & item) {
                    return containsSecret(item);
                });
            }
            if (node.is_array())
            {
                return std::any_of(node.begin(), node.end(), [](auto const & item) {
                    return containsSecret(item);
                });
            }
            return false;
        }
    } // namespace

    TEST(CredentialUsername, ProfileId_OpenRouterAndAnthropicAndCustom_PrefixedGladius)
    {
        // Arrange / Act
        auto const orId = credentialUsername("openrouter");
        auto const anthropicId = credentialUsername("anthropic");
        auto const customId = credentialUsername("custom_2");

        // Assert: stable, human-readable password-manager identities, never equal
        EXPECT_EQ(orId, "gladius-openrouter");
        EXPECT_EQ(anthropicId, "gladius-anthropic");
        EXPECT_EQ(customId, "gladius-custom_2");
        EXPECT_NE(orId, anthropicId);
        EXPECT_EQ(orId, credentialUsername("openrouter"));
    }

    TEST(CredentialUsername, ProfileIdWithUnsafeCharacters_SanitizedToAllowedSet)
    {
        // Act
        auto const sanitized = credentialUsername("weird id/../x");

        // Assert
        EXPECT_EQ(sanitized, "gladius-weird-id----x");
    }

    TEST(ProviderProfile, ToJson_ProfileHoldingModelsAndMetadata_NeverCarriesSecretField)
    {
        // Arrange
        ProviderProfile prof{
          "openai", "OpenAI", ApiType::OpenAiCompatible, "https://api.openai.com/v1", {"gpt-4o"}};
        prof.modelMetadata["gpt-4o"] = ModelMetadata{"gpt-4o", "GPT-4o", 128000};

        // Act
        auto const json = prof.toJson();
        auto const roundTripped = ProviderProfile::fromJson(json);

        // Assert
        EXPECT_FALSE(json.contains("apiKey"));
        EXPECT_FALSE(containsSecret(json));
        EXPECT_EQ(roundTripped.id, prof.id);
        EXPECT_EQ(roundTripped.endpoint, prof.endpoint);
    }

    TEST(ProviderProfile, FromJson_LegacyBlobWithApiKey_FieldIsIgnored)
    {
        // Arrange: settings written by an older build may still hold a key
        nlohmann::json legacy = {{"id", "openai"},
                                 {"name", "OpenAI"},
                                 {"apiType", "openai"},
                                 {"endpoint", "https://api.openai.com/v1"},
                                 {"models", {"gpt-4o"}},
                                 {"apiKey", kSecret}};

        // Act
        auto const prof = ProviderProfile::fromJson(legacy);
        auto const reserialized = prof.toJson();

        // Assert: the key is dropped, so saving once removes it from settings for good
        EXPECT_FALSE(containsSecret(reserialized));
        EXPECT_FALSE(reserialized.contains("apiKey"));
    }

    TEST(InMemoryCredentialStore, StoreLoadDelete_RoundTripsAndStartsEmpty)
    {
        // Arrange
        InMemoryCredentialStore store;

        // Assert: a fresh store (a fresh browser session) holds nothing
        EXPECT_FALSE(store.loadSecret(kCredentialService, "gladius-openai").has_value());

        // Act / Assert
        ASSERT_TRUE(store.storeSecret(kCredentialService, credentialUsername("openai"), kSecret));
        auto const loaded = store.loadSecret(kCredentialService, credentialUsername("openai"));
        ASSERT_TRUE(loaded.has_value());
        EXPECT_EQ(*loaded, kSecret);
        EXPECT_TRUE(store.deleteSecret(kCredentialService, credentialUsername("openai")));
        EXPECT_FALSE(store.loadSecret(kCredentialService, credentialUsername("openai")).has_value());
    }

    TEST(CreateCredentialStore, ActivePlatform_ReturnsUsableStore)
    {
        // Arrange / Act
        auto store = createCredentialStore();

        // Assert
        ASSERT_NE(store, nullptr);
        EXPECT_FALSE(store->backendName().empty());
#if defined(__EMSCRIPTEN__)
        // Browser builds must never claim a persistent backend.
        EXPECT_EQ(store->loadSecret(kCredentialService, credentialUsername("openai")),
                  std::nullopt);
#endif
    }

    TEST(ModelDiscovery, FetchModels_CredentialGivenAsArgument_SentAsBearerHeader)
    {
        // Arrange
        CapturingHttpTransport mock;
        ProviderProfile prof{
          "openai", "OpenAI", ApiType::OpenAiCompatible, "https://api.openai.com/v1", {}};
        io::CancellationToken cancel;

        // Act
        auto const res = ModelDiscovery::fetchModels(prof, kSecret, mock, cancel);

        // Assert
        EXPECT_TRUE(res.success);
        EXPECT_TRUE(mock.sendsAuthorization(kSecret));
    }

    TEST(ModelDiscovery, FetchModels_AnthropicWithoutCredential_FailsBeforeAnyRequest)
    {
        // Arrange
        CapturingHttpTransport mock;
        mock.nextResponse = HttpResponse{500, "should not be used", "", false};
        ProviderProfile prof{
          "anthropic", "Anthropic", ApiType::Anthropic, "https://api.anthropic.com/v1", {}};
        io::CancellationToken cancel;

        // Act
        auto const noKey = ModelDiscovery::fetchModels(prof, {}, mock, cancel);

        // Assert: the request is refused before it leaves, so no key is ever sent
        EXPECT_FALSE(noKey.success);
        EXPECT_TRUE(mock.lastRequest.url.empty());
        EXPECT_NE(noKey.error.find("API key"), std::string::npos);
        EXPECT_TRUE(noKey.errorInfo.isSettingsFixable());

        // Act again with a credential
        auto const withKey = ModelDiscovery::fetchModels(prof, kSecret, mock, cancel);

        // Assert
        EXPECT_FALSE(withKey.success);
        EXPECT_TRUE(mock.sendsAuthorization(kSecret));
    }

    TEST(ModelDiscovery, FetchModels_CredentialRejected_ReportedWithoutEchoingSecret)
    {
        // Arrange
        CapturingHttpTransport mock;
        mock.nextResponse =
          HttpResponse{401, R"({"error":{"message":"Invalid API key passed in"}})", "", false};
        ProviderProfile prof{
          "openai", "OpenAI", ApiType::OpenAiCompatible, "https://api.openai.com/v1", {}};
        io::CancellationToken cancel;

        // Act
        auto const res = ModelDiscovery::fetchModels(prof, kSecret, mock, cancel);

        // Assert: nothing the panel can print carries the key
        EXPECT_FALSE(res.success);
        EXPECT_EQ(res.errorInfo.kind, ProviderErrorKind::InvalidApiKey);
        EXPECT_EQ(res.error.find(kSecret), std::string::npos);
        EXPECT_EQ(res.errorInfo.message.find(kSecret), std::string::npos);
        EXPECT_EQ(res.errorInfo.summarised().find(kSecret), std::string::npos);
        EXPECT_EQ(res.errorInfo.detail.find(kSecret), std::string::npos);
    }
} // namespace gladius::agent::tests
