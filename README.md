# Signed

![Signed with a signature, a date, and text placed on a lease](docs/screenshot.png)

Sign PDFs and fill them in. Open a PDF, drop your signature, a line of text, or today's date anywhere on a page, move and size them, and save a signed copy, optionally sealed with a digital certificate so any later change to it shows. Modeled on the signing tools in Apple's Preview, and nothing more. On Omarchy, the interface follows your theme's accent color.

Built with **Qt Quick (QML)** and the Material style, **poppler** to show pages, and **qpdf** to write the signed copy. The C++ side compiles to a single executable with the QML embedded.

## Signing

- **Signature** (or *S*) places your last-used signature under the mouse pointer, or in the middle of the page you're looking at when the pointer isn't over a page. The menu next to it lists every saved signature by name.
- **Text** (or *T*) places a text box starting at the mouse pointer and starts editing it. *Shift+Enter* starts a new line; *Enter* or *Esc* finishes. A text box left empty disappears.
- **Date** (or *D*) places today's date in your locale's format, as ordinary text you can edit.
- **Drag** anything to move it, and **drag its corner** to scale it. Signatures and text remember the size you last gave them.
- **Double-click** text to edit it again.
- **Save signed copy…** (*Ctrl+S*) writes a new PDF beside the original, named `<name>-signed.pdf` by default.

The original PDF is never changed, and Signed won't save over it. The signed copy keeps the original pages exactly as they were — text stays selectable, nothing is re-rendered — with your signatures and text laid on top. Placed items stay editable until you close the PDF, so you can fix something and save again.

## Signatures

Choose **Add signature…** in the Signature menu, or drop an image on the window. Use a scan or a well-lit photo of your signature on white paper: Signed removes the paper, keeps the ink (blue stays blue), and crops to it. Slide **Paper threshold** toward *More* if shadows show up, or toward *Less* if faint strokes disappear. PNGs that are already transparent are used as they are. Give it a name like "David" or "Initials".

Signatures are saved as PNGs in `~/.local/share/signed/signatures/` (under `$XDG_DATA_HOME` if set), named after the signature. Deleting one from the menu doesn't affect anything already placed.

## Digital seal

A signature can also seal the copies you save with it. Sealing is off by default; turn it on when you add the signature, under **Digital seal**:

- **Create a certificate** makes a new one for that signature, named after it, with an optional organization.
- An existing certificate can be picked from the same menu, so several signatures can share one.
- **Import a .p12 file…** brings in a certificate from elsewhere. Its password is asked once for the import and never stored.

A sealed copy carries an invisible PKCS#7 signature over the whole document, the kind every PDF viewer understands, so any change made after you saved it shows up there. Copies saved with an unsealed signature are saved as before.

Certificates created by Signed are self-signed: they show whether the file was changed, but do not independently establish the signer's identity. Imported and hardware-token certificates depend on the viewer's trust configuration. Software certificates are stored in `~/.local/share/signed/certificates/`; Signed-created keys have no password, so anyone using this computer can seal with them.

## Hardware tokens and signed text

Signed can use a PKCS#11 token through NSS. With every Signed window closed, register a **trusted** vendor library in Signed's own certificate database:

```sh
signed token-module /absolute/path/to/vendor-pkcs11.so
```

A PKCS#11 module is executable code with the same permissions as Signed; only register a library you trust. Restart Signed after registration. The module and token must be present when signing. For a new token, choose **Unlock a token…**, select it, enter the PIN in the application, and select its certificate. Do not enter a PIN on the command line or send it to anyone. A wrong PIN may lock the device; Signed does not automatically retry.

Choose **Sign with text** to place editable text instead of a handwritten signature image and bind it to a certificate. A saved signature image can also be bound to a certificate. The text or image is a visual annotation, not proof of identity: the PDF's cryptographic signature must be checked in a PDF viewer. Signed saves a certificate-backed copy only after every requested signature succeeds; cancellation and signing errors leave an existing destination untouched.

For later operations Signed stores public certificate metadata, including a fingerprint and a hash of the token's reported manufacturer, model and serial number, not the PIN. It checks these values at signing and verifies the resulting signature against the selected certificate before publishing the copy. A device serial is not cryptographic attestation: a malicious driver or cloned device can lie about it. The certificate fingerprint is fixed when the certificate is selected; verify the certificate at that point. This does not defend against a compromised computer or prove a particular physical device. Signed verifies the PIN for each token signing operation, even if the token was already logged in. It logs out after certificate selection and signing. Tokens with a separate PIN-entry device (a protected authentication path) are not supported.

Token signing requires Poppler 26.09 or newer. The resulting token signature uses `ETSI.CAdES.detached`; the checks above establish cryptographic integrity, not qualified-signature status, certificate trust or revocation, trusted timestamping, long-term validation, or legal acceptance. Recipients' viewers may not trust the certificate issuer. The token integration is experimental and requires independent security review before production use.

## Use Signed from the command line

Signed's commands need no display, so a script or an AI agent can sign a PDF from start to finish with your saved signatures.

```sh
signed signatures                                  # the saved signatures, by name
signed add-signature "Initials" photo.jpg          # save one from a scan or photo
signed pages lease.pdf                             # page sizes in points
signed text lease.pdf --page 4                     # each line of text, with its box
signed render lease.pdf --page 4 --grid -o p4.png  # look at a page, with a 50-point grid
signed sign lease.pdf lease-signed.pdf --items items.json
```

`sign` places each item described in `items.json`: a signature by name, text, or today's date, on a page, at a position in points from the top-left corner. For example, `{"signature": "Alex Morgan", "page": 4, "x": 76, "bottom": 198, "width": 150}`. It checks every item before writing anything, reports all the problems at once, and never writes over the original. `signed help items` prints the whole format. Add `--json` to any command for structured output. Commands exit 0 on success and 1 on failure, with errors on stderr.

`signed` alone lists the commands, and `signed open [pdf]` starts the app. `signed help <command>` lists a command's options.

To teach your coding agents about Signed, run `signed skill install`. It copies a short skill to `~/.agents/skills/signed/`, where Codex finds it, and links it into `~/.claude/skills/` for Claude Code. `signed skill` prints it instead.

## Hotkeys

| Key | Action |
| --- | --- |
| *Ctrl+O* | Open a PDF |
| *Ctrl+S* | Save a signed copy |
| *S* | Place the last-used signature |
| *Shift+S* | Open the signature menu |
| *T* | Place text |
| *D* | Place today's date |
| *Enter* | Edit the selected text |
| *Arrows* / *Shift+Arrows* | Nudge the selection 1 pt / 10 pt |
| *[* / *]* | Make the selection smaller / larger |
| *Ctrl+D* | Duplicate the selection |
| *Delete*, *Backspace*, *X* | Remove the selection |
| *Esc* | Deselect / stop editing |
| *Page Up* / *Page Down* | Previous / next page |
| *Ctrl+=* / *Ctrl+-* / *Ctrl+0* | Zoom in / out / fit (or *Ctrl+scroll*) |
| *Ctrl+Z* / *Ctrl+Shift+Z* | Undo / redo |
| *Q* | Quit (asks first if there's anything unsaved) |
| *?* | Show the hotkeys in the app |

Letter keys do nothing while you're typing.

## Limits

- Password-protected PDFs can't be opened.
- Form fields aren't filled in as fields; place text over them instead.
- Signatures come from images; there's no drawing with the mouse.
- Certificates created by Signed are self-signed and are not qualified electronic signatures (QES). External certificate trust and legal status depend on the certificate, device, validation and applicable requirements.

## Requirements

- `poppler-qt6` and `qpdf`
- `nss` (certificate database and creation; poppler pulls it in anyway)
- `noto-fonts` (text is set in Noto Sans and embedded in the PDF)
- `xdg-desktop-portal` and a portal backend for the file picker

## Build

With CMake:

```bash
./bin/build
./build/signed open some.pdf
```

Run the tests (offscreen, including the command line) with `./bin/test`. The SoftHSM integration tests use isolated tokens and test keys with and without `CKA_ALWAYS_AUTHENTICATE`. They cover signing, logout, cached certificate selection, PIN rejection, cancellation, and token/certificate replacement. They need SoftHSM, OpenSC, OpenSSL, `pdfsig`, and Poppler 26.09 or newer; otherwise they are skipped. It uses `LD_PRELOAD` only for the test process to work around a SoftHSM/NSS shutdown crash; this is not a workaround for real tokens.

## License

MIT
