# ESP32 Device-to-Cloud Audio Demo

Proof of concept for the ESP32-S3-Touch-AMOLED-1.75C.

The demo has one job: after the user presses **Start**, continuously capture
audio into 10-second WAV segments and upload each closed segment over Wi-Fi
while the next segment records. Pressing **Stop** closes and uploads the final
partial segment.

This is intentionally a demo, not a production platform. The agreed scope and
acceptance conditions live in [docs/idea.md](docs/idea.md).

## Firmware

Configure these values with `idf.py menuconfig` under **Project Runtime
Configuration**:

- Wi-Fi SSID and password
- Cloud audio segment URL
- Device ID
- Collection token

### VS Code setup walkthrough

The following steps use the ESP-IDF extension for Visual Studio Code.

<details>
<summary>1. Select the serial port</summary>

Open the Command Palette and choose **ESP-IDF: Select Port to Use**.

![Select the ESP-IDF port command](docs/images/vscode-setup/01-select-port-command.png)

Select the serial port connected to the board. Its exact name may differ by
computer.

![Select the connected ESP32 serial port](docs/images/vscode-setup/02-select-serial-port.png)

</details>

<details>
<summary>2. Select the ESP32-S3 target</summary>

Open the Command Palette and choose **ESP-IDF: Set Espressif Device Target**.

![Open the ESP-IDF target command](docs/images/vscode-setup/03-set-target-command.png)

Select the connected **ESP32-S3** target.

![Select the ESP32-S3 target](docs/images/vscode-setup/04-select-esp32s3-target.png)

</details>

<details>
<summary>3. Configure the project locally</summary>

Open **ESP-IDF: SDK Configuration Editor (Menuconfig)**.

![Open the SDK Configuration Editor](docs/images/vscode-setup/05-open-sdk-configuration.png)

Search for `runtime`, then enter the Wi-Fi credentials, receiver URL, device
ID, and collection token under **Project Runtime Configuration**. Keep real
credentials and tokens only in the ignored local `sdkconfig`.

![Configure the project runtime values](docs/images/vscode-setup/06-runtime-configuration.png)

</details>

<details>
<summary>4. Build the firmware</summary>

Run **ESP-IDF: Build Your Project**.

![Run the ESP-IDF build command](docs/images/vscode-setup/07-build-project.png)

A successful build displays the firmware memory-usage summary.

![ESP-IDF build memory-usage summary](docs/images/vscode-setup/08-build-result.png)

</details>

<details>
<summary>5. Flash the firmware</summary>

Run **ESP-IDF: Flash (UART) Your Project**.

![Run the ESP-IDF UART flash command](docs/images/vscode-setup/09-flash-project.png)

Ordinary firmware flashing preserves pending audio in the storage partition.
Do not select **Erase Flash Memory from Device** unless an intentional,
operator-approved reset is required and no pending audio must survive.

</details>

The current same-LAN receiver URL is:

```text
http://<host>:8000/v1/device/audio-segments
```

`<host>` is a documentation placeholder. Configure the actual
operator-selected receiver host locally in ignored `sdkconfig`. Test work must
not change host, device, access-point, or router network settings; if the
configured endpoint is unreachable, pause and ask the operator.

Build the firmware with ESP-IDF:

```bash
idf.py build
```

### Storage provisioning

A new board, a board using the superseded SPIFFS format, or a deliberately
reset board needs an empty wear-levelled FATFS filesystem before the firmware
can start. Provision it explicitly with:

```bash
idf.py storage-flash
```

`storage-flash` is a destructive, operator-only first-provision or reset
command. Run it only when no pending audio must survive. It replaces the entire
storage partition with an empty filesystem. Ordinary `idf.py flash` does not
include the storage partition and therefore preserves pending audio.

## Demo receiver

Install the small Python receiver and run it from the repository root:

```bash
python -m venv .venv-cloud
source .venv-cloud/bin/activate
python -m pip install -r cloud/requirements.txt
export CLOUD_COLLECTION_TOKEN="replace-with-the-device-token"
uvicorn cloud.api.audio_receiver:app --host 0.0.0.0 --port 8000
```

`CLOUD_COLLECTION_TOKEN` is required and must be nonblank and match the token
configured on the device. If it is absent, empty, or whitespace-only, the
receiver rejects every upload with HTTP 503; token values are never logged or
included in error responses.

Accepted WAV files and their summaries are written to
`device-audio-segments/` by default. Set `CLOUD_AUDIO_SEGMENT_DIR` to use a
different local directory.

Run the receiver tests with:

```bash
python -m pytest -q cloud/tests
```

## Deliberately absent

There is no WebSocket audio transport, local playback, transcription,
voiceprint processing, dashboard, account system, or production
infrastructure in this proof.
