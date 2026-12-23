# op2wire

C++20 library for talking directly to a Tactrix OpenPort 2.0 cable over USB/serial for raw CAN. No J2534 DLL (`op20pt32.dll`), no `libusb`.

## What it does

- Talks the OpenPort 2.0 wire protocol directly (`ati`, `ato5`, `ar5`, etc.)
- 11-bit and 29-bit CAN TX/RX, optional 8-byte padding (`TxFlags::PadTo8`, `TxFlags::Can29Bit`)
- Hardware pass filters, periodic CAN messages, and battery voltage (`read_vbatt_mv`)
- Cancellable open and terminal disconnect handling (`Err::Disconnected`)
- Native backends on Windows (WinUSB, `openport.sys`, COM), macOS (IOKit), and Linux (sysfs + termios)
- Includes `op2wire_probe` CLI for probing cables, reading VBatt, and sniffing CAN

## Usage

Add it via CMake (`add_subdirectory` or `FetchContent`) and link `op2wire::op2wire`:

```cmake
add_subdirectory(op2wire)
target_link_libraries(my_app PRIVATE op2wire::op2wire)
```

```cpp
#include <op2wire/device.hpp>

#include <array>
#include <cstdint>
#include <iostream>
#include <memory>

int main() {
    std::unique_ptr<op2wire::Device> dev;
    if (auto st = op2wire::Device::open(dev, 500'000U); !st) {
        std::cerr << st.detail << '\n';
        if (!st.guidance.empty()) {
            std::cerr << st.guidance << '\n';
        }
        return 1;
    }

    std::uint32_t vbatt_mv = 0U;
    if (dev->read_vbatt_mv(vbatt_mv)) {
        std::cout << "VBatt: " << vbatt_mv << " mV\n";
    }

    std::uint32_t filter_id = 0U;
    if (auto st = dev->add_pass_filter(0U, 0U, filter_id); !st) {
        std::cerr << st.detail << '\n';
        return 1;
    }

    const std::array<std::uint8_t, 3> req{0x02U, 0x01U, 0x00U};
    if (auto st = dev->write_can(0x7DFU, req, 250U, op2wire::TxFlags::PadTo8); !st) {
        std::cerr << st.detail << '\n';
        return 1;
    }

    std::array<op2wire::RxFrame, 32> rx{};
    std::size_t count = 0U;
    if (dev->read_can(rx, count, 100U)) {
        for (std::size_t i = 0U; i < count; ++i) {
            std::cout << "0x" << std::hex << rx[i].can_id
                      << " [" << std::dec << rx[i].payload().size() << "]\n";
        }
    }
}
```

## Build & test

Needs CMake 3.25+, Ninja, and a C++20 compiler (MSVC 2022, GCC, or Clang).

```powershell
# Windows
.\tools\build.ps1 release
.\tools\build.ps1 tidy
.\tools\build.ps1 asan
```

```bash
# Linux / macOS
bash tools/build.sh release
bash tools/build.sh tidy
bash tools/build.sh asan
```

CMake options: `OP2WIRE_BUILD_TESTS` (`ON` at top level), `OP2WIRE_BUILD_TOOLS` (`ON` at top level), `OP2WIRE_ENABLE_ASAN` (`OFF`).

## CLI

```text
op2wire_probe probe
op2wire_probe vbatt
op2wire_probe listen [500k] [seconds]
```

- `probe`: lists cables and checks for driver/permission issues
- `vbatt`: prints OBD-II pin 16 battery voltage
- `listen`: dumps CAN frames at the given bitrate (default `500k`) for N seconds (default `5`)

## OS notes

- **Windows:** Works with [`openport-winusb`](https://github.com/prj/openport-winusb) (recommended on Windows 11 with Memory Integrity on), Zadig WinUSB, inbox USB serial, or the old `openport.sys` driver. If a broken or blocked driver is detected (Codes 1, 10, 19, 28, 39, 48, 52), `probe()` reports it with fix steps.
- **Linux:** Add your user to `dialout` (`sudo usermod -aG dialout $USER`) or add a udev rule for `0403:cc4d` / `0403:cc4c`.
- **macOS:** Uses the built-in USB serial device via IOKit, no driver install needed.

## Note

Not affiliated with Tactrix Inc. "Tactrix" and "OpenPort" are trademarks of Tactrix Inc.

## License

[MIT](LICENSE)
