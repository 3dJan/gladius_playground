# Are my API keys stored?

Short answer: **the web build of Gladius never saves your API key.** The desktop build does —
in your operating system's credential store.

This matters if you use the [Design Agent](design-agent.md) with your own provider key (BYOK).

## In the browser

- Gladius does not write the key anywhere: not to a settings file, not to browser storage, not
  into the 3MF file you download.
- **Your browser or password manager can save it**, if you accept the save prompt. That is your
  choice, not Gladius's — it is how you avoid retyping the key after every reload.
- Reloading or closing the page clears the key from Gladius. Use **"Forget key"** to drop it
  without reloading.
- While a session is running, the key is in the page's memory — that is what makes requests
  possible. A reload is not a guaranteed memory wipe, so on a shared or untrusted machine,
  treat the running tab as holding the key and revoke it at the provider if that bothers you.

**Do not want it saved?** Decline the browser's save prompt, or remove the entry later from
your password manager. It is stored under a readable name per provider, easy to find:
`gladius-openai`, `gladius-anthropic`, `gladius-ollama_2`.

The key field is a real browser form field (not part of the 3D canvas) so your password manager
can see it, offer to save it, and refill it. The username shown next to it is Gladius's identity
for that provider and is read-only on purpose — editing it would silently create a second entry.

The settings panel always tells you which credential backend is in use: **"Browser session (not
saved)"** on the web build.

## On the desktop

Desktop Gladius keeps the key in the OS credential store — Keychain on macOS, Credential Manager
on Windows, Secret Service on Linux — and edits it from the settings field. It is not written to
`settings.json`.

## If a request fails on the web build

A local model server such as `http://localhost:11434/v1` can be unreachable from a page served
from another origin (mixed-content rules, localhost-access policy, or CORS), and a hosted
provider can reject browser requests it does not allow cross-origin. Browsers report all of these
as the same generic fetch failure, so check the developer console and the provider's CORS
documentation. Requests go straight from your browser to the provider — Gladius Web has no
backend and never relays them.

## See also

- [Design Agent and MCP](design-agent.md) — configuring a provider
- [Building the WebGPU browser target](building-web.md) — serving the build over HTTP
- [Credential model and verification (developer)](architecture/web-api-credentials-model.md) —
  the security boundary, what persistence was checked, and the password-manager test plan
