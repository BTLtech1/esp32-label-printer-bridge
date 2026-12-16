# Printer reports

Label printers speak ZPL or TSPL, and the bridge has to know which. It asks once for a new printer, then
remembers. This folder lets bridge owners share what they found, so the next person's bridge sets that
printer up by itself.

How it works:

1. After you tap which test label came out, the bridge page offers **Share** (once per printer).
   It sends only the printer's name, its USB ID, the language and the bridge version. No account.
2. A small Cloudflare Worker (`worker/`) counts the answers. The sender's IP address is only used, hashed,
   to stop double votes and floods; it isn't stored. Anyone can read the tallies at `/printers.json`.
3. Once a week a GitHub Action (`.github/workflows/printer-reports.yml`) reads the tallies. Printers that
   at least 2 people agree on (and nobody disagrees) are added to `KNOWN_PRINTERS` in a pull request.
   Nothing changes until the repo owner merges it.

The Share card stays hidden until `url.txt` holds the Worker's address (the install site publishes it in
`version.json`, which the bridge page reads).

## Setting up the Worker (repo owner, once)

[![Deploy to Cloudflare](https://deploy.workers.cloudflare.com/button)](https://deploy.workers.cloudflare.com/?url=https://github.com/BTLtech1/esp32-label-printer-bridge/tree/main/reports/worker)

1. Click the button, sign in to Cloudflare, keep the suggested names, and deploy. It makes the storage
   (a KV namespace) by itself. Keep the copy of the code it makes on your GitHub private.
2. Optional: add a secret named `SALT` (any long random text) under the Worker's Settings, Variables.
3. Put the Worker's address in `url.txt` and push. The Share card appears on bridge pages after that.
4. For pull requests (instead of issues) from the weekly Action: repo Settings, Actions, General,
   tick "Allow GitHub Actions to create and approve pull requests".
