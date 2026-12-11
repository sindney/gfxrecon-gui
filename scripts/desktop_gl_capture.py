"""Add the desktop capture protocol to a staged apitrace source tree."""
import hashlib
import json
import re
import shutil
from pathlib import Path

from build_gles_agent import ROOT


def edit(source, name, replacements):
    path = source / name
    text = path.read_text(encoding="utf-8")
    for old, new in replacements:
        if old not in text:
            raise ValueError(f"Pinned apitrace changed in {name}: {old}")
        text = text.replace(old, new)
    path.write_text(text, encoding="utf-8")


def enable_capture(source):
    trace = "lib/trace/"
    shutil.copy2(ROOT / "thirdparty/apitrace-desktop/gfx_desktop_capture.hpp", source / trace)
    writer = source / trace / "trace_writer.cpp"
    # Keep the existing per-thread no-op path in the desktop build.
    patched, count = re.subn(r"#if defined\(GLES_AGENT\)\n(.*?)#endif\n",
                            r"\1", writer.read_text(encoding="utf-8"), flags=re.S)
    if count != 5:
        raise ValueError("Pinned apitrace writer changed its per-thread trace guards")
    writer.write_text(patched, encoding="utf-8")
    edit(source, trace + "trace_writer_local.hpp", [("void endLeave(void);", "void endLeave(unsigned present = unsigned(-1));")])
    edit(source, trace + "trace_writer_local.cpp", [
        ('#include "os_backtrace.hpp"', '#include "os_backtrace.hpp"\n#include "gfx_desktop_capture.hpp"'),
        ("extern thread_local bool gfxSkipCall;", "#endif\nextern thread_local bool gfxSkipCall;"),
        ("static thread_local bool lockless = false;\n#endif", "static thread_local bool lockless = false;\nstatic DesktopCapture desktopCapture;"),
        ('    lpFileName = getenv("TRACE_FILE");', '''    const auto desktopSpool = desktopCapture.Active() ? desktopCapture.Spool().u8string() : std::string{};
    lpFileName = desktopCapture.Active() ? desktopSpool.c_str() : getenv("TRACE_FILE");'''),
        ("        os::abort();\n    }\n\n    pid", '''        if (desktopCapture.Active()) {
            desktopCapture.Fail("Cannot open OpenGL history");
            return;
        }
        os::abort();
    }

    pid'''),
        ('const auto flushIntervalStr = getenv("FLUSH_EVERY_MS");',
         'const auto flushIntervalStr = desktopCapture.Active() ? nullptr : getenv("FLUSH_EVERY_MS");'),
        ("    ++acquired;\n\n    checkProcessId();", '''    if (desktopCapture.Stopped()) {
        mutex.unlock();
        lockless = true;
        gfxSkipCall = true;
        return UINT_MAX;
    }
    ++acquired;

    checkProcessId();'''),
        ("        open();\n    }\n#endif\n\n    uintptr_t", '''        open();
        if (!m_file) {
            --acquired;
            mutex.unlock();
            lockless = true;
            gfxSkipCall = true;
            return UINT_MAX;
        }
    }
#endif

    uintptr_t'''),
        ("#if defined(GLES_AGENT)\n    if (lockless)", "    if (lockless)"),
        ("    }\n#endif\n    Writer::end", "    }\n    Writer::end"),
        ("#if defined(GLES_AGENT)\n    if (call == UINT_MAX)", "    if (call == UINT_MAX)"),
        ("    }\n#endif\n    mutex.lock();\n    ++acquired;", '''    }
    mutex.lock();
    if (desktopCapture.Stopped()) {
        mutex.unlock();
        lockless = true;
        gfxSkipCall = true;
        return;
    }
    ++acquired;'''),
        ("void LocalWriter::endLeave(void)", "void LocalWriter::endLeave(unsigned present)"),
        ("    Writer::endLeave();\n    --acquired;", '''    Writer::endLeave();
    if (present != unsigned(-1) && m_file && desktopCapture.Active()) {
        desktopCapture.Present(present, *m_file);
        if (desktopCapture.Stopped()) {
            close();
            desktopCapture.Closed();
        }
    }
    --acquired;'''),
        ("#include <stdarg.h>", "#include <stdarg.h>\n#include <climits>"),
    ])
    edit(source, trace + "trace_ostream_snappy.cpp", [
        ("#include <fstream>", "#include <fstream>\n#include <filesystem>\n#include <cstdlib>"),
        ("    m_stream.open(filename, fmode);", '''#ifdef _WIN32
    if (_wgetenv(L"GFXRECON_DESKTOP_CAPTURE_DIR"))
        m_stream.open(std::filesystem::u8path(filename), fmode);
    else
#endif
        m_stream.open(filename, fmode);'''),
    ])
    edit(source, "wrappers/trace.py", [
        ("\n            print('    trace::localWriter.endLeave();')", '''
            if function.name in ('CGLFlushDrawable', 'wglSwapBuffers', 'wglSwapLayerBuffers', 'wglSwapMultipleBuffers'):
                print('    trace::localWriter.endLeave(_call);')
            else:
                print('    trace::localWriter.endLeave();')'''),
    ])


def write_capability(binary: Path):
    descriptor = Path(str(binary) + ".capabilities.json")
    descriptor.write_text(json.dumps({
        "desktop_gl_protocol": 1,
        "binary_sha256": hashlib.sha256(binary.read_bytes()).hexdigest(),
    }, indent=2) + "\n", encoding="utf-8")
    return descriptor
