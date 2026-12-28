Open topics
- Add a button to the design agent panel that opens a window whowing statistcs about the time and token usage, cache hits, group by task, nice and helpful plots
- Allow to select a cheap and an expensive model: Use the expensive model only orchestrator and as problem solver when necessary (is that still cache efficient?)
- Improve efficiency by optimizing model usage:
  - Use the cheap model for most tasks and only switch to the expensive model when necessary
  - Cache intermediate results to avoid redundant computations
  - Reduce context size where possible to save tokens (e.g. do we always need to send all previous images?). How can we reduce the context without losing important information or invalidating the cache?
  - Human: Monitor cache efficiency when switching between cheap and expensive models
  - Optimize tools: Can we reduce the number of calls (e.g. by batching requests or reusing results, we could have a SetProgramSnippets tool that handles multiple snippets at oncje)
