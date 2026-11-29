#include "common.h"
#include "config.h"
#include "format.h"
#include "ring.h"

static int failures = 0;

static void Check(int condition, const char* name)
{
    if (!condition) {
        printf("FAIL: %s\n", name);
        failures++;
    }
}

static void TestFormat(void)
{
    AmbAudioFormat source;
    AmbAudioFormat parsed;
    Format_Make(&source, 96000, 2, AMB_SAMPLE_S32, 24);
    Check(Format_Parse(&parsed, &source.wfx.Format), "parse extensible pcm");
    Check(Format_Equal(&source, &parsed), "round-trip format equality");
    Format_Make(&source, 44100, 2, AMB_SAMPLE_F32, 32);
    Check(Format_Parse(&parsed, &source.wfx.Format), "parse float");
    Check(parsed.is_float && parsed.frame_bytes == 8, "float frame layout");

    WAVEFORMATEX* co = Format_AllocCo(&source);
    Check(co && co->wFormatTag == WAVE_FORMAT_EXTENSIBLE && co->cbSize == 22,
          "alloc extensible format");
    if (co) CoTaskMemFree(co);

    Check(!Format_Parse(&parsed, NULL), "reject null format");
    AmbAudioFormat other;
    Format_Make(&other, 48000, 2, AMB_SAMPLE_F32, 32);
    Check(!Format_Equal(&source, &other), "format mismatch");
}

static void TestRing(void)
{
    AmbRing ring;
    Check(Ring_Init(&ring, 64, 8), "ring init");
    uint8_t input[64 * 8];
    uint8_t output[64 * 8];
    memset(input, 0x5A, sizeof(input));
    Check(Ring_Write(&ring, input, 32) == 32, "ring write");
    Check(Ring_Fill(&ring) == 32, "ring fill");
    Check(Ring_Read(&ring, output, 32) == 32, "ring read");
    Check(memcmp(input, output, 32 * 8) == 0, "ring data");
    Check(Ring_Fill(&ring) == 0, "ring empty");

    memset(input, 0x3C, sizeof(input));
    Check(Ring_Write(&ring, input, 48) == 48, "ring partial");
    Check(Ring_Write(&ring, input, 48) == 16, "ring capacity");
    Check(Ring_Write(&ring, input, 1) == 0, "ring full");
    Check(Ring_ReadZero(&ring, output, 64) == 64, "ring wrap read");
    Check(Ring_Fill(&ring) == 0, "ring wrap empty");
    Check(!Ring_Init(NULL, 16, 4), "reject null ring");
    Ring_Free(&ring);
    Ring_Free(&ring);
}

static void TestConfigSelection(void)
{
    AmbConfig cfg;
    memset(&cfg, 0, sizeof(cfg));
    wcscpy_s(cfg.asio_driver, 128, L"auto");

    Config_ApplySelection(&cfg, AMB_MODE_MONITOR, TRUE, AMB_MODE_EXCLUSIVE,
                          L"wasapi:{device}");
    Check(cfg.mode == AMB_MODE_MONITOR, "monitor wins over registry device");
    Check(cfg.wasapi_device[0] == 0, "monitor ignores device");

    memset(&cfg, 0, sizeof(cfg));
    wcscpy_s(cfg.asio_driver, 128, L"auto");
    Config_ApplySelection(&cfg, AMB_MODE_OFF, TRUE, AMB_MODE_ASIO, L"asio:driver");
    Check(cfg.mode == AMB_MODE_OFF, "off wins over registry device");
    Check(!wcscmp(cfg.asio_driver, L"auto"), "off ignores asio device");

    memset(&cfg, 0, sizeof(cfg));
    wcscpy_s(cfg.asio_driver, 128, L"auto");
    Config_ApplySelection(&cfg, AMB_MODE_AUTO, FALSE, AMB_MODE_AUTO, L"wasapi:{abc}");
    Check(cfg.mode == AMB_MODE_EXCLUSIVE, "auto selects wasapi device");
    Check(!wcscmp(cfg.wasapi_device, L"{abc}"), "wasapi device prefix removed");

    memset(&cfg, 0, sizeof(cfg));
    wcscpy_s(cfg.asio_driver, 128, L"auto");
    Config_ApplySelection(&cfg, AMB_MODE_EXCLUSIVE, FALSE, AMB_MODE_EXCLUSIVE, L"asio:MiniFuse");
    Check(cfg.mode == AMB_MODE_EXCLUSIVE, "exclusive ignores asio device");
    Check(!wcscmp(cfg.asio_driver, L"auto"), "exclusive keeps asio driver");

    memset(&cfg, 0, sizeof(cfg));
    wcscpy_s(cfg.asio_driver, 128, L"auto");
    Config_ApplySelection(&cfg, AMB_MODE_ASIO, TRUE, AMB_MODE_ASIO, L"asio:MiniFuse");
    Check(cfg.mode == AMB_MODE_ASIO, "asio device keeps asio mode");
    Check(!wcscmp(cfg.asio_driver, L"MiniFuse"), "asio device prefix removed");

    memset(&cfg, 0, sizeof(cfg));
    wcscpy_s(cfg.asio_driver, 128, L"auto");
    Config_ApplySelection(&cfg, AMB_MODE_EXCLUSIVE, TRUE, AMB_MODE_MONITOR, L"wasapi:{x}");
    Check(cfg.mode == AMB_MODE_MONITOR, "registry monitor mode wins");
    Check(cfg.wasapi_device[0] == 0, "registry monitor ignores device");
}

int main(void)
{
    TestFormat();
    TestRing();
    TestConfigSelection();
    if (failures) {
        printf("%d unit test(s) failed\n", failures);
        return 1;
    }
    printf("unit tests passed\n");
    return 0;
}
