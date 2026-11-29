## Scripting notes

- Every command takes `--json`. Output is one JSON document on stdout; on
  failure stdout is empty and stderr holds `{"error": "<code>", "message": "..."}`.
- Exit codes: 0 ok, 1 error, 2 bad usage or missing `--yes`, 3 not found,
  4 locked/running, 5 validation failed.
- Writes (`set`, `edit`, `version`, `convert`) take a lock on the file,
  re-read it, validate the result and write atomically, so the window and
  scripts can change the same game safely. Use `--dry-run` to see the diff.
- `launch --events` streams one JSON event per line until `{"event":"ended"}`.
