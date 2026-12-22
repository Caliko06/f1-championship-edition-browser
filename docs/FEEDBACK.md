# Player feedback

Main Menu > FEEDBACK (native row, `H.fbRow` / `H.fbSelect` in `src/runtime/hle_frontend.cpp`), the Options panel and the crash notice
open one text box (`feedbackOpen` in `src/wasm/index.html`). SEND posts `fce-feedback-1` to `POST /crash`: the player's words (up to 600
characters), build, browser, country, where (menu, race, crash) and a random id of that visit, which ties the message to a crash report
of the same visit. No name, email or IP address is stored. A failed send keeps the text.

`deploy/worker.mjs` stores messages under `feedback/YYYY-MM-DD/` in the optional `TELEMETRY` R2 bucket, with their own rate limit.
Without that binding the Worker accepts and drops them, so bind the bucket before you offer the button on your own site.

- Read them: `FCE_TELEMETRY_BUCKET=<bucket> node tools/feedback_inbox.mjs --r2 [YYYY-MM-DD]` (one UTC day), or `--inbox <dir>` for a
  local server started with `node deploy/dev_server.mjs --site <dir> --inbox <dir>`.
- Check: `node tools/qa_feedback.mjs <http://127.0.0.1:port/>` (real engine) and `node deploy/test_worker.mjs`.
