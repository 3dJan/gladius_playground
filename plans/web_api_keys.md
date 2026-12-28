
I’d give the coding agent a fairly opinionated prompt so it doesn’t drift into implementing its own vault. The key architectural constraint is: Gladius Web itself must never persist the API key.

> **Origin prompt, not documentation.** This is the brief handed to a coding agent that
> produced the current design. See [Are my API keys stored?](../docs/web-api-credentials.md)
> (user) and [Credential model in the web build](../docs/architecture/web-api-credentials-model.md)
> (developer).

# Implement password-manager-assisted API key handling for Gladius Web

Gladius has an integrated Design Agent which can use different API providers.

The native desktop version stores API credentials using the operating system's secret storage. However, Gladius Web is a completely serverless WebAssembly/WebGPU application delivered as static files. We do not want to introduce a backend just for credential storage.

Implement API-key handling for Gladius Web using the following security model:

## Goal

Gladius Web itself must NEVER persist an API key.

Instead:

1. The API key exists only in memory while Gladius Web is running.
2. The credential input should be implemented as a conventional username/password-style HTML form so that the user's browser password manager, 1Password, Bitwarden, etc. can offer to save and later autofill the API key.
3. The username identifies the API provider. This allows the password manager to keep separate credentials for different providers on the same Gladius origin.
4. Persistence is therefore delegated entirely to the user's password manager.

Example password-manager entries:

    site:     <Gladius Web origin>
    username: gladius-openai
    password: <OpenAI API key>

    site:     <Gladius Web origin>
    username: gladius-anthropic
    password: <Anthropic API key>

Gladius should never implement its own browser-based secret vault for this feature.

## Provider credential identifier

Each provider needs a stable credential identifier suitable for use as the password-manager username.

Examples:

    OpenAI            -> gladius-openai
    Anthropic         -> gladius-anthropic
    Azure AI          -> gladius-azure
    Custom provider   -> gladius-custom-<stable-name>

Do not derive an identifier from anything secret.

The identifier should remain stable across Gladius sessions and versions so that existing password-manager entries continue to work.

Prefer making the credential identifier part of the provider definition/configuration rather than scattering provider-specific conditionals throughout the UI.

## HTML/autofill semantics

Implement the credential form using normal browser credential semantics.

Conceptually:

    <form>
        <input
            name="username"
            autocomplete="username"
            value="gladius-openai">

        <input
            name="password"
            type="password"
            autocomplete="current-password">
    </form>

Adapt this to the existing Gladius/WebAssembly/ImGui architecture as necessary.

The provider identifier may be hidden or visually represented by the selected provider rather than shown as an editable username field, provided that this does not prevent password managers from recognizing the credential pair.

Do NOT implement fake authentication or pretend that the user is logging into Gladius. The username/password semantics exist to allow standards-based password-manager integration.

## Runtime behavior

When the user selects a provider:

1. Determine its stable credential identifier.
2. Present the API-key credential form.
3. Allow the browser/password manager to autofill the API key.
4. Copy/use the credential only in the in-memory provider configuration required by the Design Agent.
5. Allow the user to test the connection.
6. Keep the key only for the current application lifetime.
7. Clear the in-memory credential when appropriate, e.g. when the user explicitly disconnects/forgets the provider.

A page reload should NOT restore a key from any Gladius-controlled storage.

The password manager may autofill it again after reload. That is intentional.

## Absolutely no Gladius persistence

Verify that an API key is NEVER written to:

- localStorage
- sessionStorage
- IndexedDB
- cookies
- application settings
- URL/query parameters/fragments
- project/3MF files
- log files
- telemetry
- crash reports
- console output
- application state that is serialized
- caches or other persistent browser storage

Do not add encryption or an application-specific credential database.

If existing provider configuration objects are serialized, explicitly separate secret runtime state from serializable provider settings.

For example, prefer something conceptually similar to:

    ProviderSettings
        provider
        model
        endpoint
        ...

    ProviderRuntimeCredentials
        apiKey   // memory only, never serialized

rather than putting `apiKey` into the normal settings object and relying on individual serializers to omit it.

Follow the existing Gladius architecture and naming conventions rather than introducing these exact types if equivalent abstractions already exist.

## UI

The provider configuration should clearly communicate the security model.

Suggested wording:

    API key
    [••••••••••••••••••]

    Gladius does not save this API key. Your browser or password
    manager may offer to remember it.

    [Test connection]

Do not claim that the key is "securely stored by Gladius", because it is not stored by Gladius at all.

If useful within the existing UI, indicate the runtime state:

    Credential: Available for this session

or

    Credential: Not configured

Never display the complete key after it has been entered. If an eye/reveal button already exists in the UI framework, only reveal the value while explicitly requested by the user.

## Provider requests

Make sure the key is sent only to the intended configured API endpoint.

The password-manager integration changes only how the credential enters Gladius. It must not change the existing provider abstraction or Design Agent architecture unnecessarily.

Do not send the credential to any Gladius server.

Gladius Web is static/serverless and should remain that way.

## Security boundary

Do not attempt to solve an impossible problem by adding custom encryption.

While Gladius is using the API key, JavaScript/WASM executing in the same application can ultimately use the credential. Password-manager storage protects persistence; it does not make the credential inaccessible to the running application.

The intended security boundary is:

    Password manager
        |
        | autofill
        v
    Gladius Web
        |
        | memory only
        v
    Provider API

After Gladius is closed/reloaded:

    Gladius persisted key: NONE

The password manager may independently retain the credential.

## Tests

Add automated tests for everything that can reasonably be tested.

At minimum verify:

### Provider identity

- OpenAI produces `gladius-openai`.
- Anthropic produces `gladius-anthropic`.
- Other providers produce stable, distinct identifiers.
- Changing model selection does not unexpectedly change credential identity.

### Persistence

Verify that provider settings can be serialized/deserialized without an API key appearing anywhere.

Use a recognizable test secret, e.g.:

    SUPER_SECRET_TEST_API_KEY_123456789

Serialize every relevant settings/state representation and assert that this string is absent.

### Logs

Exercise credential setup and provider error paths and verify that the test secret does not appear in generated log messages.

### Lifecycle

Verify that:

- credential can be supplied;
- provider can use it;
- configuration without the secret can persist;
- a fresh runtime starts without the secret;
- clearing/disconnecting removes the in-memory credential.

## Manual browser test plan

Because password-manager behavior depends on browser heuristics, document a short manual test procedure for:

- Safari / iCloud Passwords
- Chrome / Google Password Manager
- Edge / Microsoft Password Manager
- Firefox
- 1Password
- Bitwarden

For each test:

1. Configure OpenAI.
2. Let the password manager save the credential.
3. Configure a second provider.
4. Save that credential separately.
5. Reload Gladius.
6. Confirm Gladius itself has no credential initially.
7. Confirm the password manager can offer/autofill the correct credential for the selected provider.
8. Switch provider and verify that the other credential is offered.
9. Verify that no key appears in browser storage controlled by Gladius.

Do not introduce browser-specific hacks until actual testing demonstrates that they are necessary.

## Implementation approach

Before changing code:

1. Inspect the existing provider abstraction.
2. Find where API keys currently enter provider configuration.
3. Identify which configuration/state objects are persisted.
4. Identify the WebAssembly/HTML boundary and how the existing UI obtains sensitive text input.
5. Determine the smallest architectural change necessary to separate persistent provider settings from runtime credentials.

Then implement the feature with minimal changes to the existing provider/agent architecture.

Do not redesign unrelated Design Agent code.

## Deliverables

Provide:

1. The implementation.
2. Tests, especially serialization/no-secret regression tests.
3. A brief description of the security boundary.
4. A list of every persistence path checked for accidental secret storage.
5. Manual password-manager interoperability test instructions.
6. Any browser/password-manager compatibility issues discovered during implementation.

## Acceptance criteria

The implementation is complete when:

- Gladius Web can use an API key without persisting it.
- Browser password managers can recognize the API credential form.
- Different providers have distinct stable credential identities.
- A reload loses all Gladius-held credential state.
- A password manager can subsequently autofill the credential again.
- API keys cannot enter normal Gladius serialization.
- API keys do not appear in logs or URLs.
- No backend service has been introduced.
- Existing desktop credential handling remains unchanged.


The main change I made compared with simply asking for a password field is the architectural separation between persistent provider configuration and ephemeral credentials. That gives you a much stronger invariant to maintain and test: a secret should be structurally incapable of ending up in normal Gladius settings serialization, rather than relying on every serializer remembering to exclude apiKey.

Yes. An ImGui InputText(..., Password) is just pixels inside the WebGL/WebGPU canvas from the browser's perspective. A password manager cannot identify it as a password field. We need a small real HTML/DOM credential form alongside the WASM application.

Emscripten explicitly supports C/C++ ↔ JavaScript interaction through mechanisms including EM_JS, EM_ASM, ccall/cwrap, and Embind.

I would use a temporary HTML overlay

Keep the Gladius settings UI in ImGui:

┌─ API Provider ─────────────────────────────┐
│                                           │
│ Provider     [ OpenAI              ▼ ]    │
│ API Key      [ Configure credential... ]  │
│                                           │
│ Model        [ gpt-...              ▼ ]   │
│                                           │
└───────────────────────────────────────────┘


Clicking Configure credential... opens a real DOM overlay:

             ┌──────────────────────────────┐
             │ OpenAI API Key               │
             │                              │
             │ API Key                      │
             │ [••••••••••••••••••••••] 🔑 │
             │                              │
             │ Gladius does not save this   │
             │ key. Your password manager   │
             │ may remember it.             │
             │                              │
             │       [Cancel] [Use key]     │
             └──────────────────────────────┘


Underneath, that's an actual HTML form:

<form id="gladius-credential-form">
    <input
        name="username"
        autocomplete="username"
        value="gladius-openai"
        style="display: ...">

    <input
        name="password"
        type="password"
        autocomplete="current-password">

    <button type="submit">Use key</button>
</form>


This is exactly the sort of semantic markup browser autofill expects. MDN notes that browsers may require inputs to have name/id, belong to a <form>, and have a submit button for autocompletion. Chrome's guidance similarly recommends real <form>, <input>, <label> and <button> elements and autocomplete="current-password".

C++ → JS → C++

The interaction could be very small.

On the C++ side:

#ifdef __EMSCRIPTEN__
void ConfigureApiKey(const Provider& provider)
{
    ShowCredentialDialog(provider.credentialId());
}
#endif


with a JS bridge exposed through EM_JS, Embind, or your existing Emscripten bridge:

EM_JS(void, ShowCredentialDialog, (const char* providerId), {
    const id = UTF8ToString(providerId);
    window.gladiusCredentials.show(id);
});


The browser layer creates/displays the DOM dialog.

Upon submit:

form.addEventListener("submit", event => {
    event.preventDefault();

    const apiKey = passwordInput.value;

    Module.setProviderCredential(
        currentProvider,
        apiKey
    );

    passwordInput.value = "";
    hideDialog();
});


And then into C++/WASM:

void SetProviderCredential(
    std::string provider,
    std::string apiKey)
{
    m_runtimeCredentials.set(
        std::move(provider),
        std::move(apiKey));
}


The provider then has the key only in WASM memory.

Don't permanently mount a hidden password form

I'd create or activate the HTML form when the user explicitly configures credentials, then clear/remove it afterwards.

That has several benefits:

no unnecessary credential sitting in the DOM;
avoids weird automatic autofill on application startup;
password managers see an intentional user-driven credential interaction;
the security boundary is clearer;
the normal Gladius UI remains 100% ImGui.
But there's an interesting variant

We could actually make the DOM input visually match and overlay an ImGui rectangle.

ImGui draws:

API Key  [                        ]


but leaves that rectangle empty.

A real absolutely positioned HTML <input type="password"> then sits exactly over it:

Canvas               DOM
------               ---
ImGui label
"API Key"     +      <input type=password>
                     positioned over canvas


This gives you a field that visually appears to be part of Gladius while actually being browser-native.

I wouldn't start there, though. Docking, DPI scaling, canvas resizing and scrolling make keeping DOM coordinates aligned with ImGui coordinates somewhat annoying.

For one security-sensitive form, a centered HTML modal is much simpler and less fragile.

One concern with our provider-as-username idea

There is a subtle issue worth testing.

Password credentials are origin-bound. MDN's credential documentation describes the username as the credential ID and the credential itself as associated with the document origin.

So:

https://gladius.example

gladius-openai     -> sk-...
gladius-anthropic  -> sk-ant-...


is structurally reasonable.

However, password managers have their own heuristics around saving credentials from forms. We shouldn't assume every one will automatically save/update a password just because our application consumed the submit event.

So I'd prototype this little WASM ↔ DOM bridge before building the full provider settings feature, and test Safari/iCloud Passwords, Chrome, Edge, 1Password and Bitwarden.

I'd structure Gladius Web this way
┌─────────────────────────────────────────────┐
│                 Gladius C++                 │
│                                             │
│  ImGui UI                Design Agent       │
│     │                         │             │
│     │                         │             │
│     └── CredentialStore ──────┘             │
│               │                             │
│          memory only                        │
└───────────────┼─────────────────────────────┘
                │
          Emscripten bridge
                │
┌───────────────▼─────────────────────────────┐
│            Browser integration              │
│                                             │
│     Temporary HTML credential dialog        │
│                                             │
│     username = gladius-openai               │
│     password = <API key>                    │
│                                             │
└───────────────▲─────────────────────────────┘
                │
          Password manager


I'd especially keep CredentialStore an abstraction shared with the desktop conceptually:

class CredentialStore
{
public:
    virtual std::optional<Secret>
        getCredential(ProviderId provider) = 0;
};


Then conceptually:

DesktopCredentialStore
    └── macOS Keychain / Windows secret store

WebCredentialStore
    └── ephemeral WASM memory
        ↑
        HTML password-manager dialog supplies value


That keeps the Design Agent completely unaware of whether it is running desktop or WebAssembly.

And I think that's the cleanest design: ImGui owns the application UX; a tiny native HTML modal exists solely as a browser credential boundary. It isn't trying to reproduce the settings UI in HTML. Its existence has one purpose: give the browser and password manager some actual semantic DOM to work with.