# API credentials in the web build

The web build of Gladius never persists a BYOK API key. The key is typed into a real
HTML form, so the browser or its password manager can save and re-fill it. During use,
the key has transient copies in the DOM, JavaScript, WebAssembly strings, and request
handling. Closing or reloading the page removes Gladius's active session state, but
does not guarantee secure erasure of old bytes from browser or process memory.

This page describes the credential model, the security boundary, what persistence was
checked, and how to verify password-manager interoperability by hand.

## Why not the normal settings field

Desktop Gladius edits the API key in an ImGui `InputText(..., Password)` field and keeps
the secret in the OS credential store (Keychain, Credential Manager, Secret Service).
Both parts of that are wrong for the browser:

- A native file dialog and the OS keychain do not exist in the browser.
- An ImGui text field is pixels inside the WebGL/WebGPU canvas. A password manager sees
  one canvas element, so it can neither recognise the field nor offer to fill it.

So the browser build uses a small DOM form layered over the canvas. Everything else -
which provider talks to which endpoint, which model is selected, all the per-request
tunables - stays in ImGui and in the normal settings file.

## Security boundary

No custom encryption is involved, because there is nothing for it to protect. The
intended boundary is:

```
Password manager
    |
    | autofill into the DOM form
    v
Gladius Web (DOM / JavaScript / WASM / Fetch memory during this session)
    |
    | HTTPS request to the provider
    v
Provider API
```

While Gladius is running, JavaScript and WASM in the same application can use the
credential - that is what it is for. What the design guarantees is persistence, not memory zeroization:

    after a page reload, Gladius's in-memory credential store: EMPTY

The password manager may independently keep the credential; that choice belongs to the
user and the browser, not to Gladius. C++ strings and browser-managed strings or request
buffers can leave transient copies that Gladius cannot reliably overwrite. Treat the
browser session as trusted with the key while it is in use, and do not rely on reload as
a secure memory wipe.

## Credential identity per provider

Password managers key saved credentials on a username, and autofill is origin-bound.
Every provider profile therefore has a stable, human-readable, non-secret username
derived from its profile id:

```
gladius-<profile id>
```

Examples: `gladius-openai`, `gladius-anthropic`, `gladius-openrouter`,
`gladius-ollama_2`. Characters outside `[A-Za-z0-9_-]` are replaced with `-`, so the
name stays typeable and comparable. The identity depends only on the profile id:
changing the endpoint or model list does not change it, and two profiles never share
one credential. The name is shown in the settings row so the entry can be found in the
password manager.

The form itself uses standard autofill semantics - `autocomplete="username"` on a
read-only username field and `autocomplete="current-password"` on the API key field -
and it is a real `<form>` with a submit button, because a submit is what makes browsers
offer to save the credential. Cancel discards the typed text and never reaches the
provider.

## Runtime behaviour

- The key is entered into the DOM form, copied into WASM memory, and handed to the
  credential store for the current session. The form fields are cleared immediately and
  the submitting JavaScript drops its local reference after hand-off; neither action
  guarantees zeroization of browser-managed copies.
  The hand-over needs `_malloc`, `_free` and `HEAPU8` on the Emscripten `Module`, which
  [src/CMakeLists.txt](../gladius/src/CMakeLists.txt) exports explicitly; without those
  exports the form closes but the key never reaches the application.
- Provider requests resolve their credential at send time. A key is never read from a
  settings object; `ProviderProfile` has no key field at all, so a secret cannot be
  serialized by accident.
- "Forget key" drops the in-memory credential. A page reload drops all of them.
- The image-provider key uses the same DOM form on the web build.
- Desktop behaviour is unchanged: the OS credential store, edited from the ImGui field.
  The settings panel reports which backend is in use ("Keychain" on macOS,
  "Browser session (not saved)" on the web build).

## Persistence paths checked

Every place Gladius writes state was checked so that no API key can appear in it:

| Path | Written on web | Can contain a key |
| --- | --- | --- |
| `settings.json` (`ConfigManager`, `providerProfiles` = `ProviderProfile::toJson`) | session-local virtual FS only | no - `toJson` has no key field, `fromJson` ignores a legacy `apiKey` |
| `AgentImageProvider` settings block (`apiType`, `endpoint`, `model`, `defaultSize`) | session-local virtual FS only | no - key excluded; the image key goes to the credential store on desktop |
| `agent_session.json` (design graph, conversation, todos, snippet, document path) | session-local virtual FS only | no |
| 3MF document sidecar (`setAgentSessionJson`: graph, conversation, todos) | on download | no |
| Provider request dumps for diagnostics (`ProviderRequestDump`) | developer opt-in | no - payload only, headers are not dumped |
| Browser storage (localStorage / IndexedDB / IDBFS) | not used | no - the build does not link `-lidbfs.js` and mounts no IDBFS |
| Telemetry / analytics | not present | n/a |
| URLs | provider endpoints only | no - keys travel in `Authorization` / `x-api-key` headers |

The web build's virtual filesystem (MEMFS) is destroyed on reload, which is a second
line of defence rather than the mechanism: no settings file holds a key in the first
place.

## Manual password-manager test plan

Autofill heuristics differ per browser and per extension, so each combination is worth
one pass. Password managers deliberately do not save or fill on `file://` origins, so
serve the build over HTTP first:

```
cd gladius/out/build/web-release/web
python3 -m http.server 8080
```

Open `http://localhost:8080/gladius.html`, then:

1. Design Agent ▸ Settings ▸ **Setup Wizard...** and pick the OpenAI preset (or use
   **+ Profile** for a custom endpoint).
2. In the credential row press **Configure credential...** and confirm the browser offers
   to save the username `gladius-openai` with the typed key.
3. Repeat for a second provider (for example Anthropic).
4. Reload the page.
5. Confirm Gladius reports "Credential: not configured" for both profiles - Gladius
   itself kept nothing.
6. Press **Configure credential...** for OpenAI and confirm the manager offers or
   autofills the OpenAI key.
7. Switch the primary model to the Anthropic profile and confirm the *other* credential
   is the one offered.
8. Check DevTools ▸ Application ▸ Local / Session / IndexedDB for the origin: Gladius
   must not have written a key anywhere.

Browsers and managers to cover:

| Browser / manager | Notes to record |
| --- | --- |
| Safari / iCloud Passwords | Keychain autofill from the DOM form is the reference case |
| Chrome / Google Password Manager | |
| Edge / Microsoft Password Manager | |
| Firefox (built-in logins) | |
| 1Password browser extension | |
| Bitwarden browser extension | |

Browser-specific hacks are intentionally absent. If one of the combinations above fails,
record what the manager saw (field names, form structure) and fix the narrowest piece of
markup; do not add per-browser code paths until a real failure is reproduced.

### Endpoint access on the web build

A local endpoint such as `http://localhost:11434/v1` may be blocked when the page is
served from another origin, for example by mixed-content rules, localhost-access policy,
or CORS. A hosted provider may also reject browser requests that it does not allow via
CORS. Browsers often expose these cases as the same generic fetch failure, so Gladius
cannot reliably identify which cause applies; inspect the browser's developer tools and
the provider's CORS documentation. Browser requests go directly to the configured
endpoint; Gladius does not proxy them through a relay.

## Known compatibility notes

- The username field is read-only on purpose: the value is Gladius's credential identity,
  and letting it be edited would silently create a second password-manager entry.
- `autocomplete="current-password"` (not `new-password`) is what makes managers offer the
  existing entry for this username.
- Password managers only act on secure contexts, so `http://localhost` is acceptable for
  testing and a deployed page needs `https://`.

## Tests

The invariant "a secret cannot be serialized" is enforced by unit tests in
`gladius/tests/unittests/Credential_tests.cpp`: credential usernames per provider and the
sanitising rule, `ProviderProfile::toJson` / `fromJson` with a recognisable test secret,
in-memory store lifecycle (supply → use → fresh runtime empty → forget), and provider
error paths that must not echo the secret. `Provider_tests.cpp` covers the credential
parameter being passed explicitly to model discovery.
