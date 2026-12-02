/* Copyright 2025 the SumatraPDF project authors (see AUTHORS file).
   License: GPLv3 */

#include "base/Base.h"

#include "Print.h"

// ng: the paper-format table is outside the OS_WIN guard: the properties
// window asks for it on every platform, printing only on Windows

struct PaperSizeDesc {
    float minDx, maxDx;
    float minDy, maxDy;
    PaperFormat paperFormat;
};

// clang-format off
static PaperSizeDesc gPaperSizes[] = {
    // common ISO 216 formats (metric)
    {
        16.53f, 16.55f,
        23.38f, 23.40f,
        PaperFormat::A2,
    },
    {
        11.68f, 11.70f,
        16.53f, 16.55f,
        PaperFormat::A3,
    },
    {
        8.26f, 8.28f,
        11.68f, 11.70f,
        PaperFormat::A4,
    },
    {
        5.82f, 5.85f,
        8.26f, 8.28f,
        PaperFormat::A5,
    },
    {
        4.08f, 4.10f,
        5.82f, 5.85f,
        PaperFormat::A6,
    },
    // common US/ANSI formats (imperial)
    {
        8.49f, 8.51f,
        10.99f, 11.01f,
        PaperFormat::Letter,
    },
    {
        8.49f, 8.51f,
        13.99f, 14.01f,
        PaperFormat::Legal,
    },
    {
        10.99f, 11.01f,
        16.99f, 17.01f,
        PaperFormat::Tabloid,
    },
    {
        5.49f, 5.51f,
        8.49f, 8.51f,
        PaperFormat::Statement,
    }
};
// clang-format on

static bool fInRange(float x, float min, float max) {
    return x >= min && x <= max;
}

PaperFormat GetPaperFormatFromSizeApprox(SizeF size) {
    float dx = size.dx;
    float dy = size.dy;
    if (dx > dy) {
        std::swap(dx, dy);
    }
    for (const PaperSizeDesc& desc : gPaperSizes) {
        bool ok = fInRange(dx, desc.minDx, desc.maxDx) && fInRange(dy, desc.minDy, desc.maxDy);
        if (ok) {
            return desc.paperFormat;
        }
    }
    return PaperFormat::Other;
}

#if OS_WIN

#include "base/Pixmap.h"
#include "base/ScopedWin.h"
#include "base/File.h"
#include "base/UITask.h"
#include "base/Win.h"

#include "gui/UIModels.h"
#include "gui/Dpi.h"

#include "Settings.h"
#include "DocController.h"
#include "EngineBase.h"
#include "base/GuessFileType.h"
#include "EngineAll.h"
#include "AppSettings.h"
#include "ChmModel.h"
#include "MarkdownModel.h"
#include "DisplayModel.h"
#include "TextSelection.h"
#include "ProgressUpdateUI.h"
#include "Notifications.h"
#include "SumatraPDF.h"
#include "MainWindow.h"
#include "AIChatTypes.h"
#include "WindowTab.h"
#include "Selection.h"
#include "SumatraDialogs.h"
#include "Translations.h"
#include "resource.h"
#include "PrintWin11.h"

#include "SumatraLog.h"

class AbortCookieManager {
    Mutex cookieAccess;
    bool isAborted = false;

  public:
    AbortCookie* cookie = nullptr;

    AbortCookieManager() = default;
    ~AbortCookieManager() { Clear(); }

    void Abort() {
        ScopedMutex scope(&cookieAccess);
        isAborted = true;
        if (cookie) {
            cookie->Abort();
        }
    }

    bool IsAborted() {
        ScopedMutex scope(&cookieAccess);
        return isAborted;
    }

    void Clear() {
        AbortCookie* toDelete = nullptr;
        {
            ScopedMutex scope(&cookieAccess);
            toDelete = cookie;
            cookie = nullptr;
        }
        delete toDelete;
    }
};

struct PrintData {
    Printer* printer = nullptr;
    EngineBase* engine = nullptr;
    Vec<PRINTPAGERANGE> ranges; // empty when printing a selection
    Vec<SelectionOnPage> sel;   // empty when printing a page range
    Print_Advanced_Data advData;
    int rotation = 0;
    // CmdToggleMirror: print as shown
    bool mirror = false;
    ProgressUpdateCb progressCb;
    AbortCookieManager* abortCookie = nullptr;

    PrintData(EngineBase* engine, Printer* printer, Vec<PRINTPAGERANGE>& ranges, Print_Advanced_Data& advData,
              int rotation = 0, Vec<SelectionOnPage>* sel = nullptr) {
        this->printer = printer;
        this->advData = advData;
        this->rotation = rotation;
        // prefer an independent engine for the print thread: Clone() and (as a
        // fallback) re-loading from the file both re-read the document from disk.
        this->engine = engine->Clone();
        if (!this->engine) {
            // re-create engine from file to avoid sharing with render cache
            Str path = engine->FilePath();
            logf("PrintData: engine->Clone() failed for '%s', re-creating\n", path ? path : StrL("(null)"));
            if (path) {
                this->engine = CreateEngineFromFile(path, nullptr, false);
            }
        }
        if (!this->engine) {
            // Clone and reload both failed - almost always because the file was
            // moved or deleted after opening (issue #5790). The document is still
            // loaded in memory, so print from the original engine directly.
            // EngineMupdf is safe to use from the print thread (Ctx() hands out a
            // per-thread fz_context) and printing only reads, so sharing it with
            // the UI thread is fine. Before this, printing failed silently.
            logf("PrintData: clone/reload failed, printing from the original in-memory engine\n");
            this->engine = engine;
            this->engine->AddRef();
        }
        if (!sel) {
            this->ranges = ranges;
        } else {
            this->sel = *sel;
        }
    }

    ~PrintData() {
        delete printer;
        SafeEngineRelease(&engine);
    }
};

void Printer::SetDevMode(DEVMODEW* dm) {
    free((void*)devMode);
    devMode = dm;
}

Printer::~Printer() {
    str::Free(name);
    str::Free(output);
    str::Free(docName);
    free((void*)devMode);
    free((void*)papers);
    free((void*)paperSizes);
    free((void*)bins);
}

static void AppendPrinterAttributes(str::Builder& out, DWORD attr) {
    struct {
        DWORD flag;
        Str name;
    } flags[] = {
        {PRINTER_ATTRIBUTE_QUEUED, StrL("QUEUED")},
        {PRINTER_ATTRIBUTE_DIRECT, StrL("DIRECT")},
        {PRINTER_ATTRIBUTE_DEFAULT, StrL("DEFAULT")},
        {PRINTER_ATTRIBUTE_SHARED, StrL("SHARED")},
        {PRINTER_ATTRIBUTE_NETWORK, StrL("NETWORK")},
        {PRINTER_ATTRIBUTE_HIDDEN, StrL("HIDDEN")},
        {PRINTER_ATTRIBUTE_LOCAL, StrL("LOCAL")},
        {PRINTER_ATTRIBUTE_ENABLE_DEVQ, StrL("ENABLE_DEVQ")},
        {PRINTER_ATTRIBUTE_KEEPPRINTEDJOBS, StrL("KEEPPRINTEDJOBS")},
        {PRINTER_ATTRIBUTE_DO_COMPLETE_FIRST, StrL("DO_COMPLETE_FIRST")},
        {PRINTER_ATTRIBUTE_WORK_OFFLINE, StrL("WORK_OFFLINE")},
        {PRINTER_ATTRIBUTE_ENABLE_BIDI, StrL("ENABLE_BIDI")},
        {PRINTER_ATTRIBUTE_RAW_ONLY, StrL("RAW_ONLY")},
        {PRINTER_ATTRIBUTE_PUBLISHED, StrL("PUBLISHED")},
        {PRINTER_ATTRIBUTE_FAX, StrL("FAX")},
        {PRINTER_ATTRIBUTE_TS, StrL("TS")},
    };
    for (auto& f : flags) {
        if (attr & f.flag) {
            out.Append(fmt("\n    %s", f.name));
        }
    }
}

static void AppendPrinterStatus(str::Builder& out, DWORD status) {
    struct {
        DWORD flag;
        Str name;
    } flags[] = {
        {PRINTER_STATUS_PAUSED, StrL("PAUSED")},
        {PRINTER_STATUS_ERROR, StrL("ERROR")},
        {PRINTER_STATUS_PENDING_DELETION, StrL("PENDING_DELETION")},
        {PRINTER_STATUS_PAPER_JAM, StrL("PAPER_JAM")},
        {PRINTER_STATUS_PAPER_OUT, StrL("PAPER_OUT")},
        {PRINTER_STATUS_MANUAL_FEED, StrL("MANUAL_FEED")},
        {PRINTER_STATUS_PAPER_PROBLEM, StrL("PAPER_PROBLEM")},
        {PRINTER_STATUS_OFFLINE, StrL("OFFLINE")},
        {PRINTER_STATUS_IO_ACTIVE, StrL("IO_ACTIVE")},
        {PRINTER_STATUS_BUSY, StrL("BUSY")},
        {PRINTER_STATUS_PRINTING, StrL("PRINTING")},
        {PRINTER_STATUS_OUTPUT_BIN_FULL, StrL("OUTPUT_BIN_FULL")},
        {PRINTER_STATUS_NOT_AVAILABLE, StrL("NOT_AVAILABLE")},
        {PRINTER_STATUS_WAITING, StrL("WAITING")},
        {PRINTER_STATUS_PROCESSING, StrL("PROCESSING")},
        {PRINTER_STATUS_INITIALIZING, StrL("INITIALIZING")},
        {PRINTER_STATUS_WARMING_UP, StrL("WARMING_UP")},
        {PRINTER_STATUS_TONER_LOW, StrL("TONER_LOW")},
        {PRINTER_STATUS_NO_TONER, StrL("NO_TONER")},
        {PRINTER_STATUS_PAGE_PUNT, StrL("PAGE_PUNT")},
        {PRINTER_STATUS_USER_INTERVENTION, StrL("USER_INTERVENTION")},
        {PRINTER_STATUS_OUT_OF_MEMORY, StrL("OUT_OF_MEMORY")},
        {PRINTER_STATUS_DOOR_OPEN, StrL("DOOR_OPEN")},
        {PRINTER_STATUS_SERVER_UNKNOWN, StrL("SERVER_UNKNOWN")},
        {PRINTER_STATUS_POWER_SAVE, StrL("POWER_SAVE")},
    };
    bool any = false;
    for (auto& f : flags) {
        if (status & f.flag) {
            out.Append(fmt("\n    %s", f.name));
            any = true;
        }
    }
    if (!any) {
        out.Append(StrL("\n    READY"));
    }
}

// DC_BINNAMES / DC_PAPERNAMES slot sizes, in WCHARs
constexpr int kBinNameLen = 24;
constexpr int kPaperNameLen = 64;

static void AppendDeviceCapabilities(str::Builder& out, const WCHAR* nameW, const WCHAR* portW) {
    // paper bins
    DWORD bins = DeviceCapabilitiesW(nameW, portW, DC_BINS, nullptr, nullptr);
    DWORD binNames = DeviceCapabilitiesW(nameW, portW, DC_BINNAMES, nullptr, nullptr);
    if (0 == bins) {
        out.Append(StrL("  no paper bins available\n"));
    } else if (bins == (DWORD)-1) {
        out.Append(fmt("  error: call to DeviceCapabilities failed with error %#x\n", GetLastError()));
    } else {
        WORD* binValues = AllocArrayTemp<WORD>((int)bins);
        DeviceCapabilitiesW(nameW, portW, DC_BINS, (WCHAR*)binValues, nullptr);
        // drivers can report a different number of names: missing ones stay empty
        int nBinNames = (binNames == (DWORD)-1) ? 0 : (int)binNames;
        WCHAR* binNameValues = AllocArrayTemp<WCHAR>(kBinNameLen * std::max((int)bins, nBinNames));
        if (nBinNames > 0) {
            DeviceCapabilitiesW(nameW, portW, DC_BINNAMES, binNameValues, nullptr);
        }
        for (DWORD j = 0; j < bins; j++) {
            // a name that fills its slot has no NUL
            WCHAR* name = binNameValues + (kBinNameLen * (size_t)j);
            TempStr s = ToUtf8Temp(WStr(name, (int)wcsnlen(name, kBinNameLen)));
            out.Append(fmt("  bin %d: '%s' (%d)\n", (int)j, s, binValues[j]));
        }
    }

    // paper sizes
    DWORD papers = DeviceCapabilitiesW(nameW, portW, DC_PAPERS, nullptr, nullptr);
    DWORD paperNames = DeviceCapabilitiesW(nameW, portW, DC_PAPERNAMES, nullptr, nullptr);
    if (papers > 0 && papers != (DWORD)-1) {
        WORD* paperValues = AllocArrayTemp<WORD>((int)papers);
        DeviceCapabilitiesW(nameW, portW, DC_PAPERS, (WCHAR*)paperValues, nullptr);
        int nPaperNames = (paperNames == (DWORD)-1) ? 0 : (int)paperNames;
        WCHAR* paperNameValues = AllocArrayTemp<WCHAR>(kPaperNameLen * std::max((int)papers, nPaperNames));
        if (nPaperNames > 0) {
            DeviceCapabilitiesW(nameW, portW, DC_PAPERNAMES, paperNameValues, nullptr);
        }
        // paper sizes in tenths of a millimeter
        POINT* paperSizes = AllocArrayTemp<POINT>((int)papers);
        DeviceCapabilitiesW(nameW, portW, DC_PAPERSIZE, (WCHAR*)paperSizes, nullptr);
        out.Append(StrL("  paper sizes:\n"));
        for (DWORD j = 0; j < papers; j++) {
            WCHAR* name = paperNameValues + (kPaperNameLen * (size_t)j);
            TempStr s = ToUtf8Temp(WStr(name, (int)wcsnlen(name, kPaperNameLen)));
            POINT sz = paperSizes[j];
            out.Append(fmt("    '%s' (id %d, %.1f x %.1f mm)\n", s, paperValues[j], sz.x / 10.0, sz.y / 10.0));
        }
    }

    // min/max custom paper size (dimensions packed in return value: LOWORD=width, HIWORD=height)
    DWORD minRes = DeviceCapabilitiesW(nameW, portW, DC_MINEXTENT, nullptr, nullptr);
    if (minRes != (DWORD)-1) {
        DWORD maxRes = DeviceCapabilitiesW(nameW, portW, DC_MAXEXTENT, nullptr, nullptr);
        int minW = LOWORD(minRes), minH = HIWORD(minRes);
        int maxW = LOWORD(maxRes), maxH = HIWORD(maxRes);
        out.Append(fmt("  custom paper size range: %.1f x %.1f mm to %.1f x %.1f mm\n", minW / 10.0, minH / 10.0,
                       maxW / 10.0, maxH / 10.0));
    }

    // duplex
    DWORD duplex = DeviceCapabilitiesW(nameW, portW, DC_DUPLEX, nullptr, nullptr);
    out.Append(fmt("  duplex: %s\n", Str(duplex == 1 ? "yes" : "no")));

    // color
    DWORD color = DeviceCapabilitiesW(nameW, portW, DC_COLORDEVICE, nullptr, nullptr);
    out.Append(fmt("  color: %s\n", Str(color == 1 ? "yes" : "no")));

    // copies
    DWORD copies = DeviceCapabilitiesW(nameW, portW, DC_COPIES, nullptr, nullptr);
    if (copies != (DWORD)-1) {
        out.Append(fmt("  max copies: %d\n", (int)copies));
    }

    // collate
    DWORD collate = DeviceCapabilitiesW(nameW, portW, DC_COLLATE, nullptr, nullptr);
    out.Append(fmt("  collation: %s\n", Str(collate == 1 ? "yes" : "no")));

    // orientation
    DWORD orient = DeviceCapabilitiesW(nameW, portW, DC_ORIENTATION, nullptr, nullptr);
    if (orient != (DWORD)-1 && orient != 0) {
        out.Append(fmt("  landscape rotation: %d degrees\n", (int)orient));
    }

    // resolutions
    DWORD nRes = DeviceCapabilitiesW(nameW, portW, DC_ENUMRESOLUTIONS, nullptr, nullptr);
    if (nRes > 0 && nRes != (DWORD)-1) {
        LONG* resPairs = AllocArrayTemp<LONG>(2 * (int)nRes);
        DeviceCapabilitiesW(nameW, portW, DC_ENUMRESOLUTIONS, (WCHAR*)resPairs, nullptr);
        out.Append(StrL("  resolutions:"));
        for (DWORD j = 0; j < nRes; j++) {
            LONG xDpi = resPairs[(size_t)j * 2];
            LONG yDpi = resPairs[(j * 2) + 1];
            out.Append(fmt(" %dx%d", (int)xDpi, (int)yDpi));
        }
        out.Append(StrL("\n"));
    }

    // N-up (pages per sheet)
    DWORD nup = DeviceCapabilitiesW(nameW, portW, DC_NUP, nullptr, nullptr);
    if (nup > 0 && nup != (DWORD)-1) {
        DWORD* nupValues = AllocArrayTemp<DWORD>((int)nup);
        DeviceCapabilitiesW(nameW, portW, DC_NUP, (WCHAR*)nupValues, nullptr);
        out.Append(StrL("  pages per sheet (N-up):"));
        for (DWORD j = 0; j < nup; j++) {
            out.Append(fmt(" %d", (int)nupValues[j]));
        }
        out.Append(StrL("\n"));
    }

    // media types
    DWORD nMedia = DeviceCapabilitiesW(nameW, portW, DC_MEDIATYPENAMES, nullptr, nullptr);
    if (nMedia > 0 && nMedia != (DWORD)-1) {
        // media type names are 64 WCHARs each
        WCHAR* mediaNames = AllocArrayTemp<WCHAR>(64 * (int)nMedia);
        DeviceCapabilitiesW(nameW, portW, DC_MEDIATYPENAMES, mediaNames, nullptr);
        DWORD* mediaValues = AllocArrayTemp<DWORD>((int)nMedia);
        DeviceCapabilitiesW(nameW, portW, DC_MEDIATYPES, (WCHAR*)mediaValues, nullptr);
        out.Append(StrL("  media types:\n"));
        for (DWORD j = 0; j < nMedia; j++) {
            const WCHAR* entry = mediaNames + (64 * (size_t)j);
            int entryLen = (int)wcsnlen(entry, 64);
            TempStr s = ToUtf8Temp(WStr(entry, entryLen));
            out.Append(fmt("    '%s' (%d)\n", s, (int)mediaValues[j]));
        }
    }
}

static void AppendDevModeInfo(str::Builder& out, DEVMODEW* dm) {
    if (!dm) {
        return;
    }
    out.Append(StrL("  devmode defaults:\n"));
    if (dm->dmFields & DM_ORIENTATION) {
        Str s = dm->dmOrientation == DMORIENT_PORTRAIT ? StrL("portrait") : StrL("landscape");
        out.Append(fmt("    orientation: %s\n", s));
    }
    if (dm->dmFields & DM_PAPERSIZE) {
        out.Append(fmt("    paper size id: %d\n", (int)dm->dmPaperSize));
    }
    if (dm->dmFields & DM_PAPERLENGTH) {
        out.Append(fmt("    paper length: %.1f mm\n", dm->dmPaperLength / 10.0));
    }
    if (dm->dmFields & DM_PAPERWIDTH) {
        out.Append(fmt("    paper width: %.1f mm\n", dm->dmPaperWidth / 10.0));
    }
    if (dm->dmFields & DM_COPIES) {
        out.Append(fmt("    copies: %d\n", (int)dm->dmCopies));
    }
    if (dm->dmFields & DM_PRINTQUALITY) {
        out.Append(fmt("    print quality: %d dpi\n", (int)dm->dmPrintQuality));
    }
    if (dm->dmFields & DM_YRESOLUTION) {
        out.Append(fmt("    y resolution: %d dpi\n", (int)dm->dmYResolution));
    }
    if (dm->dmFields & DM_COLOR) {
        Str s = dm->dmColor == DMCOLOR_COLOR ? StrL("color") : StrL("monochrome");
        out.Append(fmt("    color: %s\n", s));
    }
    if (dm->dmFields & DM_DUPLEX) {
        Str s = StrL("unknown");
        if (dm->dmDuplex == DMDUP_SIMPLEX) {
            s = StrL("simplex");
        } else if (dm->dmDuplex == DMDUP_HORIZONTAL) {
            s = StrL("horizontal");
        } else if (dm->dmDuplex == DMDUP_VERTICAL) {
            s = StrL("vertical");
        }
        out.Append(fmt("    duplex: %s\n", s));
    }
    if (dm->dmFields & DM_COLLATE) {
        out.Append(fmt("    collate: %s\n", Str(dm->dmCollate == DMCOLLATE_TRUE ? "yes" : "no")));
    }
}

void GetPrintersInfo(str::Builder& out) {
    PRINTER_INFO_2* info2Arr = nullptr;
    DWORD bufSize = 0;
    DWORD printersCount = 0;
    DWORD flags = PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS;
    BOOL ok = EnumPrintersW(flags, nullptr, 2, nullptr, 0, &bufSize, &printersCount);
    if (ok != 0 || GetLastError() == ERROR_INSUFFICIENT_BUFFER) {
        info2Arr = (PRINTER_INFO_2*)calloc(bufSize, 1);
        if (info2Arr != nullptr) {
            ok = EnumPrintersW(flags, nullptr, 2, (LPBYTE)info2Arr, bufSize, &bufSize, &printersCount);
        }
    }
    if (ok == 0 || !info2Arr) {
        out.Append(fmt("Call to EnumPrinters failed with error %#x", GetLastError()));
        free(info2Arr);
        return;
    }
    TempStr defName = GetDefaultPrinterNameTemp();
    out.Append(fmt("Default printer: \"%s\"\n", defName));
    for (DWORD i = 0; i < printersCount; i++) {
        PRINTER_INFO_2& info = info2Arr[i];
        const WCHAR* nameW = info.pPrinterName;
        const WCHAR* portW = info.pPortName;
        DWORD attr = info.Attributes;
        TempStr name = ToUtf8Temp(nameW);
        TempStr port = ToUtf8Temp(portW);
        out.Append(fmt("Printer: \"%s\"\n", name));
        out.Append(fmt("  port: %s\n", port));

        if (info.pDriverName) {
            out.Append(fmt("  driver: %s\n", ToUtf8Temp(info.pDriverName)));
        }
        if (info.pShareName && info.pShareName[0]) {
            out.Append(fmt("  share name: %s\n", ToUtf8Temp(info.pShareName)));
        }
        if (info.pComment && info.pComment[0]) {
            out.Append(fmt("  comment: %s\n", ToUtf8Temp(info.pComment)));
        }
        if (info.pLocation && info.pLocation[0]) {
            out.Append(fmt("  location: %s\n", ToUtf8Temp(info.pLocation)));
        }
        if (info.pPrintProcessor) {
            out.Append(fmt("  print processor: %s\n", ToUtf8Temp(info.pPrintProcessor)));
        }
        if (info.pDatatype) {
            out.Append(fmt("  datatype: %s\n", ToUtf8Temp(info.pDatatype)));
        }

        out.Append(fmt("  queued jobs: %d\n", (int)info.cJobs));

        out.Append(fmt("  status: %#x", info.Status));
        AppendPrinterStatus(out, info.Status);
        out.Append(StrL("\n"));

        out.Append(fmt("  attributes: %#x", attr));
        AppendPrinterAttributes(out, attr);
        out.Append(StrL("\n"));

        AppendDevModeInfo(out, info.pDevMode);
        AppendDeviceCapabilities(out, nameW, portW);
        out.Append(StrL("\n"));
    }
    free(info2Arr);
}

// get all the important info about a printer
Printer* NewPrinter(Str printerName) {
    HANDLE hPrinter = nullptr;
    LONG ret = 0;
    Printer* printer = nullptr;
    WCHAR* printerNameW = CWStrTemp(printerName);
    BOOL ok = OpenPrinterW(printerNameW, &hPrinter, nullptr);
    if (!ok) {
        return nullptr;
    }

    LONG structSize = 0;
    LPDEVMODE devMode = nullptr;

    DWORD needed = 0;
    GetPrinterW(hPrinter, 2, nullptr, 0, &needed);
    PRINTER_INFO_2* info = (PRINTER_INFO_2*)AllocArray<BYTE>((int)needed);
    if (info) {
        ok = GetPrinterW(hPrinter, 2, (LPBYTE)info, needed, &needed);
    }
    if (!ok || !info || needed <= sizeof(PRINTER_INFO_2)) {
        goto Exit;
    }

    /* ask for the size of DEVMODE struct */
    structSize = DocumentPropertiesW(nullptr, hPrinter, printerNameW, nullptr, nullptr, 0);
    if (structSize < sizeof(DEVMODEW)) {
        goto Exit;
    }
    devMode = (DEVMODEW*)AllocZero(nullptr, structSize);

    // Get the default DevMode for the printer and modify it for your needs.
    ret = DocumentPropertiesW(nullptr, hPrinter, printerNameW, devMode, nullptr, DM_OUT_BUFFER);
    if (IDOK != ret) {
        goto Exit;
    }

    printer = new Printer();
    printer->name = str::Dup(printerName);
    printer->devMode = devMode;
    devMode = nullptr;

    {
        DWORD n = DeviceCapabilitiesW(printerNameW, nullptr, DC_PAPERS, nullptr, nullptr);
        DWORD n2 = DeviceCapabilitiesW(printerNameW, nullptr, DC_PAPERNAMES, nullptr, nullptr);
        DWORD n3 = DeviceCapabilitiesW(printerNameW, nullptr, DC_PAPERSIZE, nullptr, nullptr);
        if (n != n2 || n != n3 || 0 == n || ((DWORD)-1 == n)) {
            delete printer;
            printer = nullptr;
            goto Exit;
        }
        printer->nPaperSizes = (int)n;
        printer->papers = AllocArray<WORD>((int)n);
        WCHAR* paperNamesSeq = AllocArrayTemp<WCHAR>((kPaperNameLen * (int)n) + 1);
        printer->paperSizes = AllocArray<POINT>((int)n);

        DeviceCapabilitiesW(printerNameW, nullptr, DC_PAPERS, (WCHAR*)printer->papers, nullptr);
        DeviceCapabilitiesW(printerNameW, nullptr, DC_PAPERNAMES, paperNamesSeq, nullptr);
        DeviceCapabilitiesW(printerNameW, nullptr, DC_PAPERSIZE, (WCHAR*)printer->paperSizes, nullptr);

        for (int i = 0; i < (int)n; i++) {
            WCHAR* nameW = paperNamesSeq + ((size_t)i * kPaperNameLen);
            TempStr name = ToUtf8Temp(WStr(nameW, (int)wcsnlen(nameW, kPaperNameLen)));
            printer->paperNames.Append(name);
        }
    }

    {
        DWORD n = DeviceCapabilitiesW(printerNameW, nullptr, DC_BINS, nullptr, nullptr);
        DWORD n2 = DeviceCapabilitiesW(printerNameW, nullptr, DC_BINNAMES, nullptr, nullptr);
        if (n != n2 || ((DWORD)-1 == n)) {
            delete printer;
            printer = nullptr;
            goto Exit;
        }
        printer->nBins = (int)n;
        // it's ok for nBins to be 0, it means there's only one, default bin
        if (n > 0) {
            printer->bins = AllocArray<WORD>((int)n);
            WCHAR* binNamesSeq = AllocArrayTemp<WCHAR>((kBinNameLen * (int)n) + 1);
            DeviceCapabilitiesW(printerNameW, nullptr, DC_BINS, (WCHAR*)printer->bins, nullptr);
            DeviceCapabilitiesW(printerNameW, nullptr, DC_BINNAMES, binNamesSeq, nullptr);
            for (int i = 0; i < (int)n; i++) {
                WCHAR* nameW = binNamesSeq + ((size_t)i * kBinNameLen);
                TempStr name = ToUtf8Temp(WStr(nameW, (int)wcsnlen(nameW, kBinNameLen)));
                printer->binNames.Append(name);
            }
        }
    }

Exit:
    ClosePrinter(hPrinter);
    free(info);
    free(devMode);
    return printer;
}

static void SetCustomPaperSize(Printer* printer, SizeF size) {
    auto* devMode = printer->devMode;
    devMode->dmPaperSize = 0;
    devMode->dmPaperWidth = (short)size.dx;
    devMode->dmPaperLength = (short)size.dy;
    devMode->dmFields |= DM_PAPERSIZE | DM_PAPERWIDTH | DM_PAPERLENGTH;
}

// Make sure dy > dx i.e. it's tall not wide
static Size NormalizePaperSize(Size s) {
    if (s.dy > s.dx) {
        return {s.dx, s.dy};
    }
    return {s.dy, s.dx};
}

// ng: orig shows a win32 MessageBox with no owner. Our MessageBoxWarning() is
// a gpui dialog that needs a live window and a running frame loop, which the
// command-line print path has neither of, so this is a raw message box.
static void MessageBoxWarningCond(bool show, Str msg, Str title) {
    logf("%s: %s\n", title, msg);
    if (!show) {
        return;
    }
#if defined(SUMATRA_NG)
    MsgBoxWarning(nullptr, msg, title);
#else
    MessageBoxWarning(nullptr, msg, title);
#endif
}

static RectF BoundSelectionOnPage(const Vec<SelectionOnPage>& sel, int pageNo) {
    RectF bounds;
    for (int i = 0; i < len(sel); i++) {
        if (sel[i].pageNo == pageNo) {
            bounds = bounds.Union(sel[i].rect);
        }
    }
    return bounds;
}

static short GetPaperSize(EngineBase* engine, int pageNo = 1);
static void SetDevModePaperSizeForPage(DEVMODEW* devMode, EngineBase* engine, int pageNo);

// Positive finite zoom only. Virtual printers (e.g. Foxit PDF) sometimes return
// zero LOGPIXELS / HORZRES / PHYSICAL*, which produced zoom <= 0 and tripped
// EngineImages::TransformPoint ReportIf (debug report 8c15f2fd1000001).
static bool IsValidPrintZoom(float zoom) {
    return zoom > 0 && isfinite(zoom);
}

static float SafePrintDiv(float num, float den) {
    if (!(den > 0) || !isfinite(den) || !isfinite(num)) {
        return 0;
    }
    float q = num / den;
    return isfinite(q) ? q : 0;
}

// If zoom is invalid, log printer geometry once and fall back to dpiFactor or 1.
static float SanitizePrintZoom(float zoom, float fallback, Str why, Size paperSize, Rect printable, float dpiX,
                               float dpiY, float fileDPI, float dpiFactor, Str printerName) {
    if (IsValidPrintZoom(zoom)) {
        return zoom;
    }
    logf(
        "PrintToDevice: invalid zoom=%g (%s); paper=%dx%d printable=(%d,%d %dx%d) "
        "LOGPIXELS=%g/%g fileDPI=%g dpiFactor=%g printer='%s'\n",
        zoom, why, paperSize.dx, paperSize.dy, printable.x, printable.y, printable.dx, printable.dy, dpiX, dpiY,
        fileDPI, dpiFactor, printerName);
    if (IsValidPrintZoom(fallback)) {
        return fallback;
    }
    return 1.f;
}

void SetPrintAdvancedDefaults(Print_Advanced_Data* advanced) {
    advanced->dpiOverride = gSettings->printerDefaults.printDpi;
    advanced->autoRotate = gSettings->printerDefaults.autoRotate;
}

// An image resolution override controls 1:1 printing for scans, image folders
// and comic books. Document formats with physical page units ignore it.
static float PrintFileDPI(EngineBase& engine, const Print_Advanced_Data& advanced) {
    float fileDPI = IsEngineImages(&engine) ? advanced.dpiOverride : 0;
    if (!(fileDPI > 0) || !isfinite(fileDPI)) {
        fileDPI = engine.fileDPI;
    }
    if (!(fileDPI > 0) || !isfinite(fileDPI)) {
        fileDPI = 96.f;
    }
    return fileDPI;
}

PrintPageLayout CalculatePrintPageLayout(EngineBase& engine, int pageNo, const Print_Advanced_Data& advanced,
                                         Size paperSize, Rect printable, float dpiX, float dpiY, bool printPortrait,
                                         Str printerName) {
    float fileDPI = PrintFileDPI(engine, advanced);
    float dpiFactor = std::min(SafePrintDiv(dpiX, fileDPI), SafePrintDiv(dpiY, fileDPI));
    if (!IsValidPrintZoom(dpiFactor)) {
        dpiFactor = 1.f;
    }

    SizeF pageSize = engine.PageMediabox(pageNo).Size();
    int rotation = 0;
    if (advanced.autoRotate && pageSize.dx > pageSize.dy) {
        rotation += 90;
        std::swap(pageSize.dx, pageSize.dy);
    }
    rotation = (rotation % 180) == 0 ? 0 : 270;
    if (!printPortrait) {
        rotation = (rotation + 90) % 360;
        std::swap(pageSize.dx, pageSize.dy);
    }
    if (advanced.extraRotation != 0) {
        rotation = (rotation + advanced.extraRotation) % 360;
        if (advanced.extraRotation == 90 || advanced.extraRotation == 270) {
            std::swap(pageSize.dx, pageSize.dy);
        }
    }

    float zoom = dpiFactor;
    Point offset(-printable.x, -printable.y);
    float pageDx = pageSize.dx > 0 ? pageSize.dx : 1.f;
    float pageDy = pageSize.dy > 0 ? pageSize.dy : 1.f;
    Rect stretch;
    bool isStretch = advanced.scale == PrintScaleAdv::Stretch;
    bool isCustom = advanced.scale == PrintScaleAdv::None && advanced.customScale > 0;

    if (isStretch) {
        zoom = std::max(SafePrintDiv((float)printable.dx, pageDx), SafePrintDiv((float)printable.dy, pageDy));
        offset = Point(0, 0);
        stretch = Rect(0, 0, printable.dx, printable.dy);
    } else if (advanced.scale != PrintScaleAdv::None) {
        RectF rect = engine.PageContentBox(pageNo, RenderTarget::Print);
        if (rect.IsEmpty() || rect.dx <= 0 || rect.dy <= 0) {
            rect = engine.PageMediabox(pageNo);
        }
        RectF contentBox = engine.Transform(rect, pageNo, 1.0, rotation);
        float contentDx = contentBox.dx > 0 ? contentBox.dx : pageDx;
        float contentDy = contentBox.dy > 0 ? contentBox.dy : pageDy;
        zoom = std::min(
            SafePrintDiv((float)printable.dx, contentDx),
            std::min(SafePrintDiv((float)printable.dy, contentDy),
                     std::min(SafePrintDiv((float)paperSize.dx, pageDx), SafePrintDiv((float)paperSize.dy, pageDy))));
        if (advanced.scale == PrintScaleAdv::Shrink && dpiFactor < zoom) {
            zoom = dpiFactor;
        }
        offset.x += (int)((float)paperSize.dx - (pageSize.dx * zoom)) / 2;
        offset.y += (int)((float)paperSize.dy - (pageSize.dy * zoom)) / 2;
        RectF onPaper((float)printable.x + (float)offset.x + (contentBox.x * zoom),
                      (float)printable.y + (float)offset.y + (contentBox.y * zoom), contentBox.dx * zoom,
                      contentBox.dy * zoom);
        if (onPaper.x < (float)printable.x) {
            offset.x += (int)((float)printable.x - onPaper.x);
        } else if (onPaper.BR().x > (float)printable.BR().x) {
            offset.x -= (int)(onPaper.BR().x - (float)printable.BR().x);
        }
        if (onPaper.y < (float)printable.y) {
            offset.y += (int)((float)printable.y - onPaper.y);
        } else if (onPaper.BR().y > (float)printable.BR().y) {
            offset.y -= (int)(onPaper.BR().y - (float)printable.BR().y);
        }
    } else if (isCustom) {
        // a percentage of the actual size, centered on the paper
        zoom = dpiFactor * advanced.customScale / 100.f;
        offset.x += (int)((float)paperSize.dx - (pageSize.dx * zoom)) / 2;
        offset.y += (int)((float)paperSize.dy - (pageSize.dy * zoom)) / 2;
        offset.x += (int)lroundf(advanced.customOffsetX * dpiX);
        offset.y += (int)lroundf(advanced.customOffsetY * dpiY);
    }

    zoom = SanitizePrintZoom(zoom, dpiFactor, StrL("page"), paperSize, printable, dpiX, dpiY, fileDPI, dpiFactor,
                             printerName);
    if (advanced.centerHorizontally && advanced.scale == PrintScaleAdv::None && !isCustom) {
        offset.x += (int)((float)paperSize.dx - (pageSize.dx * zoom)) / 2;
    }

    PrintPageLayout layout;
    layout.zoom = zoom;
    layout.rotation = rotation;
    layout.offset = offset;
    layout.stretch = stretch;
    layout.isStretch = isStretch;
    return layout;
}

// Rasterize a page (or, for selections, a page-space sub-rectangle of it) onto
// the printer HDC in horizontal device-pixel bands. Banding bounds peak memory
// regardless of page size / printer DPI, replacing the old "shrink to half
// resolution if the whole-page bitmap can't be allocated" fallback that quietly
// degraded print quality. `pageRectFull` is the page-space area to print (the
// page mediabox, or a selection rectangle). When `stretchTo` is null the content
// is placed 1:1 at `offset`; otherwise it is scaled to fill `*stretchTo`.
// Returns true if at least one band was rendered and blitted.
static bool PrintPageInBands(EngineBase& engine, HDC hdc, int pageNo, float zoom, int rotation,
                             const RectF& pageRectFull, Point offset, const Rect* stretchTo, RenderTarget target,
                             AbortCookieManager* abortCookie, const ProgressUpdateCb& progressCb, bool mirror = false) {
    if (!IsValidPrintZoom(zoom)) {
        logf("PrintPageInBands: rejecting zoom=%g page=%d\n", zoom, pageNo);
        return false;
    }
    RectF devFull = engine.Transform(pageRectFull, pageNo, zoom, rotation);
    int fullW = (int)lroundf(devFull.dx);
    int fullH = (int)lroundf(devFull.dy);
    if (fullW <= 0 || fullH <= 0) {
        return false;
    }
    Rect devTarget = stretchTo ? *stretchTo : Rect(offset.x, offset.y, fullW, fullH);

    // cap peak bitmap memory per band (RGBA pixels); 16 MB keeps memory small
    // while keeping the band/blit count low for normal pages
    const i64 kMaxBandBytes = 16LL * 1024 * 1024;
    int bandH = (int)std::max((i64)1, kMaxBandBytes / ((i64)fullW * 4));
    bandH = std::min(bandH, fullH);

    bool anyOk = false;
    int dy0 = 0;
    while (dy0 < fullH) {
        if (WasCanceled(progressCb) || (abortCookie && abortCookie->IsAborted())) {
            break;
        }
        int h = std::min(bandH, fullH - dy0);
        // the page-space rectangle whose rendering produces exactly this band of
        // device rows; the inverse transform handles rotation (a horizontal
        // device band maps to a page strip along whatever axis matches)
        RectF devBand(devFull.x, devFull.y + (float)dy0, devFull.dx, (float)h);
        RectF pageBand = engine.Transform(devBand, pageNo, zoom, rotation, /* inverse */ true);

        RenderPageArgs args(pageNo, zoom, rotation, &pageBand, target);
        if (abortCookie) {
            if (abortCookie->IsAborted()) {
                break;
            }
            args.cookie_out = &abortCookie->cookie;
        }
        // 24bpp: v4 (XPS) drivers render a 32bpp band as a slower RGBA PNG
        Pixmap* bmp = PixmapToBgr(engine.RenderPage(args));
        if (abortCookie) {
            abortCookie->Clear();
        }
        // BlitPixmap() draws a heap-backed pixmap through StretchDIBits, so only
        // a missing pixel buffer is a failure. Requiring a DIB section (hbmp)
        // threw away every band the image engine rendered -- it returns heap
        // pixmaps -- and printed a blank page (issue #6150).
        if (!bmp || !bmp->data) {
            FreePixmap(bmp);
            // couldn't allocate even a band: try thinner bands before giving up,
            // so we still print at full resolution (never the old whole-page shrink)
            if (bandH > 1) {
                bandH = std::max(1, bandH / 2);
                continue; // retry the same dy0 with a thinner band
            }
            break;
        }

        // place this band: device rows [dy0, dy0+h) of the full [0, fullH) output,
        // mapped into devTarget (1:1 when not stretching). Compute the bottom edge
        // the same way so adjacent bands meet with no seam.
        // a band is the page's full width, so flipping it mirrors the page
        if (mirror) {
            FlipPixmapHorizontally(bmp);
        }
        Rect rc;
        rc.x = devTarget.x;
        rc.dx = devTarget.dx;
        rc.y = devTarget.y + (int)((i64)dy0 * devTarget.dy / fullH);
        int yBot = devTarget.y + (int)((i64)(dy0 + h) * devTarget.dy / fullH);
        rc.dy = yBot - rc.y;
        if (BlitPixmap(bmp, hdc, rc)) {
            anyOk = true;
        }
        FreePixmap(bmp);
        dy0 += h;
    }
    return anyOk;
}

// Ranges come from the print dialog or -print-settings and can name pages past
// the end, e.g. when the document was reloaded with fewer pages
static Vec<PRINTPAGERANGE> ClampPageRanges(const Vec<PRINTPAGERANGE>& ranges, int nPages) {
    Vec<PRINTPAGERANGE> res;
    DWORD last = (DWORD)nPages;
    for (PRINTPAGERANGE r : ranges) {
        if (nPages < 1 || (r.nFromPage > last && r.nToPage > last)) {
            continue;
        }
        r.nFromPage = limitValue(r.nFromPage, (DWORD)1, last);
        r.nToPage = limitValue(r.nToPage, (DWORD)1, last);
        VecAppend(res, r);
    }
    return res;
}

static bool SkipPageForRange(PrintRangeAdv range, DWORD pageNo) {
    bool isOdd = pageNo % 2 != 0;
    return (range == PrintRangeAdv::Even && isOdd) || (range == PrintRangeAdv::Odd && !isOdd);
}

// The paper as the printer reports it, in device pixels: shared by the real
// print job and the print preview so both lay the pages out identically
struct PrintGeometry {
    Size paperSize;
    Rect printable;
    float dpiX = 96.f;
    float dpiY = 96.f;
    float dpiFactor = 1.f;
    bool portrait = true;
};

// hdc is a printer DC or IC; devMode may be null
static PrintGeometry GetPrintGeometry(HDC hdc, const DEVMODEW* devMode, const Print_Advanced_Data& advanced,
                                      float fileDPI, Str printerName) {
    PrintGeometry g;
    int physW = GetDeviceCaps(hdc, PHYSICALWIDTH);
    int physH = GetDeviceCaps(hdc, PHYSICALHEIGHT);
    int offX = GetDeviceCaps(hdc, PHYSICALOFFSETX);
    int offY = GetDeviceCaps(hdc, PHYSICALOFFSETY);
    int horz = GetDeviceCaps(hdc, HORZRES);
    int vert = GetDeviceCaps(hdc, VERTRES);
    float logPixelsX = (float)GetDeviceCaps(hdc, LOGPIXELSX);
    float logPixelsY = (float)GetDeviceCaps(hdc, LOGPIXELSY);

    Size paperSize(physW, physH);
    Rect printable(offX, offY, horz, vert);

    bool capsOk = paperSize.dx > 0 && paperSize.dy > 0 && printable.dx > 0 && printable.dy > 0 && logPixelsX > 0 &&
                  logPixelsY > 0 && isfinite(logPixelsX) && isfinite(logPixelsY);
    if (!capsOk) {
        // Virtual PDF printers sometimes return zeros for paper/printable/DPI
        // (debug report 8c15f2fd1000001: Foxit Reader PDF Printer + CBR).
        logf(
            "PrintToDevice: bad printer caps PHYSICAL=%dx%d printable=(%d,%d %dx%d) "
            "LOGPIXELS=%g/%g printer='%s' — applying fallbacks\n",
            physW, physH, offX, offY, horz, vert, logPixelsX, logPixelsY, printerName);
        if (!(logPixelsX > 0) || !isfinite(logPixelsX)) {
            logPixelsX = 96.f;
        }
        if (!(logPixelsY > 0) || !isfinite(logPixelsY)) {
            logPixelsY = 96.f;
        }
        if (paperSize.dx <= 0) {
            paperSize.dx = (int)(8.5f * logPixelsX); // Letter-ish
        }
        if (paperSize.dy <= 0) {
            paperSize.dy = (int)(11.f * logPixelsY);
        }
        if (printable.dx <= 0) {
            printable.dx = paperSize.dx;
        }
        if (printable.dy <= 0) {
            printable.dy = paperSize.dy;
        }
    }

    float dpiFactor = std::min(logPixelsX / fileDPI, logPixelsY / fileDPI);
    if (!IsValidPrintZoom(dpiFactor)) {
        logf("PrintToDevice: bad dpiFactor=%g (LOGPIXELS=%g/%g fileDPI=%g), using 1\n", dpiFactor, logPixelsX,
             logPixelsY, fileDPI);
        dpiFactor = 1.f;
    }

    bool portrait = paperSize.dx < paperSize.dy;
    if (devMode && (devMode->dmFields & DM_ORIENTATION)) {
        portrait = DMORIENT_PORTRAIT == devMode->dmOrientation;
    }
    if (advanced.rotation == PrintRotationAdv::Portrait) {
        portrait = true;
    } else if (advanced.rotation == PrintRotationAdv::Landscape) {
        portrait = false;
    }

    g.paperSize = paperSize;
    g.printable = printable;
    g.dpiX = logPixelsX;
    g.dpiY = logPixelsY;
    g.dpiFactor = dpiFactor;
    g.portrait = portrait;
    return g;
}

// zoom for printing a selection whose page-space bounding box is `bounds`
static float CalcSelectionPrintZoom(const RectF& bounds, Rect printable, float dpiFactor,
                                    const Print_Advanced_Data& advanced) {
    PrintScaleAdv scale = advanced.scale;
    SizeF bSize = bounds.Size();
    float bdx = bSize.dx > 0 ? bSize.dx : 1.f;
    float bdy = bSize.dy > 0 ? bSize.dy : 1.f;
    float zoom = std::min(SafePrintDiv((float)printable.dx, bdx), SafePrintDiv((float)printable.dy, bdy));
    // use the correct zoom values, if the page fits otherwise
    // and the user didn't ask for anything else (default setting)
    if (PrintScaleAdv::Shrink == scale) {
        zoom = std::min(dpiFactor, zoom);
    } else if (PrintScaleAdv::None == scale) {
        zoom = dpiFactor;
        if (advanced.customScale > 0) {
            zoom = dpiFactor * advanced.customScale / 100.f;
        }
    }
    return zoom;
}

// where one rectangle of a selection lands, relative to the printable area
static Point CalcSelectionPrintOffset(const RectF& clipRegion, const RectF& bounds, float zoom, Rect printable,
                                      const Print_Advanced_Data& advanced) {
    SizeF bSize = bounds.Size();
    Point offset((int)((clipRegion.x - bounds.x) * zoom), (int)((clipRegion.y - bounds.y) * zoom));
    if (advanced.scale != PrintScaleAdv::None || advanced.customScale > 0) {
        // center the selection on the physical paper
        offset.x += (int)((float)printable.dx - (bSize.dx * zoom)) / 2;
        offset.y += (int)((float)printable.dy - (bSize.dy * zoom)) / 2;
    }
    return offset;
}

// the printer may adjust a DEVMODE it's handed; validate it as per
// https://docs.microsoft.com/en-us/windows/win32/printdocs/documentproperties
static void ValidatePrinterDevMode(Printer* printer) {
    if (!printer || !printer->devMode) {
        return;
    }
    WCHAR* printerName = CWStrTemp(printer->name);
    DWORD mode = DM_IN_BUFFER | DM_OUT_BUFFER;
    HANDLE hPrinter = nullptr;
    BOOL ok = OpenPrinterW(printerName, &hPrinter, nullptr);
    if (ok && hPrinter) {
        DocumentPropertiesW(nullptr, hPrinter, printerName, printer->devMode, printer->devMode, mode);
    }
    ClosePrinter(hPrinter);
}

static bool PrintToDevice(const PrintData& pd) {
    ReportIf(!pd.engine);
    if (!pd.engine) {
        logf("PrintToDevice: !pd.engine\n");
        return false;
    }
    ReportIf(!pd.printer);
    if (!pd.printer) {
        logf("PrintToDevice: !pd.printer\n");
        return false;
    }

    logf("PrintToDevice: printer: '%s', file: '%s'\n", pd.printer->name, pd.engine->FilePath());
    auto progressCb = pd.progressCb;
    auto* abortCookie = pd.abortCookie;
    int res;

    EngineBase& engine = *pd.engine;
    EnsureFullLayout(pd.engine);

    DOCINFOW di{};
    di.cbSize = sizeof(DOCINFO);
    if (pd.printer->docName) {
        di.lpszDocName = CWStrTemp(pd.printer->docName);
    } else if (gPluginMode) {
        TempStr fileName = url::GetFileNameTemp(gPluginURL);
        // fall back to a generic "filename" instead of the more confusing temporary filename
        if (len(fileName) == 0) {
            fileName = StrL("filename");
        }
        di.lpszDocName = CWStrTemp(fileName);
    } else {
        // use just the file name (not the full path) as the print job name:
        // other apps do the same, and some printer drivers/spoolers choke on
        // long or non-ASCII full paths as the job name (issue #2166)
        di.lpszDocName = CWStrTemp(path::GetBaseNameTemp(engine.FilePath()));
    }
    if (pd.printer->output) {
        di.lpszOutput = CWStrTemp(pd.printer->output);
    }

    Vec<PRINTPAGERANGE> ranges = ClampPageRanges(pd.ranges, engine.PageCount());
    int current = 1, total = 0;
    if (len(pd.sel) == 0) {
        if (len(ranges) == 0) {
            logf("PrintToDevice: no pages in range, %d pages\n", engine.PageCount());
            return false;
        }
        for (int i = 0; i < len(ranges); i++) {
            int dir = ranges[i].nFromPage > ranges[i].nToPage ? -1 : 1;
            for (DWORD pageNo = ranges[i].nFromPage; pageNo != ranges[i].nToPage + dir; pageNo += dir) {
                if (!SkipPageForRange(pd.advData.range, pageNo)) {
                    total++;
                }
            }
        }
    } else {
        for (int pageNo = 1; pageNo <= engine.PageCount(); pageNo++) {
            if (!BoundSelectionOnPage(pd.sel, pageNo).IsEmpty()) {
                total++;
            }
        }
    }
    // even / odd pages only can legitimately leave none
    ReportIf(total <= 0 && pd.advData.range == PrintRangeAdv::All);
    if (0 == total) {
        logf("PrintToDevice: total == 0\n");
        return false;
    }

    UpdateProgress(progressCb, current, total);

    auto* devMode = pd.printer->devMode;
    // http://blogs.msdn.com/b/oldnewthing/archive/2012/11/09/10367057.aspx
    WCHAR* printerName = CWStrTemp(pd.printer->name);

    // TODO: maybe do this in NewPrinter?
    ValidatePrinterDevMode(pd.printer);

    AutoDeleteDC hdc{CreateDCW(nullptr, printerName, nullptr, devMode)};
    if (!hdc) {
        logf("PrintToDevice: CreateDCW('%s') failed\n", pd.printer->name);
        return false;
    }

    // for PDF Printer, this shows a file dialog to pick file name for destination PDF
    res = StartDoc(hdc, &di);
    if (res <= 0) {
        logf("PrintToDevice: StartDoc() failed with %d\n", res);
        return false;
    }

    // MM_TEXT: Each logical unit is mapped to one device pixel.
    // Positive x is to the right; positive y is down.
    SetMapMode(hdc, MM_TEXT);

    float fileDPI = PrintFileDPI(engine, pd.advData);
    if (fileDPI != engine.fileDPI) {
        logf("PrintToDevice: dpi override %g (file says %g)\n", fileDPI, engine.fileDPI);
    }
    // paper geometry; recomputed per page when printing mixed page sizes (#533)
    Size paperSize;
    Rect printable;
    float dpiFactor = 1.0f;
    float logPixelsX = 96.f;
    float logPixelsY = 96.f;
    bool bPrintPortrait = false;
    auto computeGeometry = [&] {
        PrintGeometry g = GetPrintGeometry(hdc, devMode, pd.advData, fileDPI, pd.printer->name);
        paperSize = g.paperSize;
        printable = g.printable;
        logPixelsX = g.dpiX;
        logPixelsY = g.dpiY;
        dpiFactor = g.dpiFactor;
        bPrintPortrait = g.portrait;
    };
    computeGeometry();

    if (len(pd.sel) > 0) {
        for (int pageNo = 1; pageNo <= engine.PageCount(); pageNo++) {
            RectF bounds = BoundSelectionOnPage(pd.sel, pageNo);
            if (bounds.IsEmpty()) {
                continue;
            }

            UpdateProgress(progressCb, current, total);

            StartPage(hdc);

            float zoom = CalcSelectionPrintZoom(bounds, printable, dpiFactor, pd.advData);
            zoom = SanitizePrintZoom(zoom, dpiFactor, StrL("selection"), paperSize, printable, logPixelsX, logPixelsY,
                                     fileDPI, dpiFactor, pd.printer->name);

            for (int i = 0; i < len(pd.sel); i++) {
                if (pd.sel[i].pageNo != pageNo) {
                    continue;
                }

                RectF* clipRegion = &pd.sel[i].rect;
                Point offset = CalcSelectionPrintOffset(*clipRegion, bounds, zoom, printable, pd.advData);

                PrintPageInBands(engine, hdc, pd.sel[i].pageNo, zoom, pd.rotation, *clipRegion, offset, nullptr,
                                 RenderTarget::Print, abortCookie, progressCb, pd.mirror);
            }
            // TODO: abort if !ok?

            res = EndPage(hdc);
            bool wasCanceled = WasCanceled(progressCb);
            if (res <= 0 || wasCanceled) {
                logf("PrintToDevice: EndPage() failed with %d or wasCanceled: %d\n", res, (int)wasCanceled);
                AbortDoc(hdc);
                return false;
            }
            current++;
        }

        res = EndDoc(hdc);
        if (res <= 0) {
            logf("PrintToDevice: EndDoc() failed with %d\n", res);
            return false;
        }
        return true;
    }

    // print all the pages the user requested
    for (int i = 0; i < len(ranges); i++) {
        int dir = ranges[i].nFromPage > ranges[i].nToPage ? -1 : 1;
        for (DWORD pageNo = ranges[i].nFromPage; pageNo != ranges[i].nToPage + dir; pageNo += dir) {
            if (SkipPageForRange(pd.advData.range, pageNo)) {
                continue;
            }
            UpdateProgress(progressCb, current, total);

            // for mixed page size documents, set the paper size to match this
            // page before printing it, so each page goes to the right paper/tray
            // (issue #533). ResetDC must be called outside of StartPage/EndPage.
            if (pd.advData.perPagePaperSize && devMode) {
                SetDevModePaperSizeForPage(devMode, &engine, (int)pageNo);
                ResetDCW(hdc, devMode);
                computeGeometry();
            }

            res = StartPage(hdc);
            if (res <= 0) {
                logf("PrintToDevice: StartPage() failed with %d\n", res);
                continue;
            }

            PrintPageLayout layout = CalculatePrintPageLayout(engine, (int)pageNo, pd.advData, paperSize, printable,
                                                              logPixelsX, logPixelsY, bPrintPortrait, pd.printer->name);
            RectF mediabox = engine.PageMediabox((int)pageNo);
            if (layout.isStretch) {
                PrintPageInBands(engine, hdc, (int)pageNo, layout.zoom, layout.rotation, mediabox, Point(0, 0),
                                 &layout.stretch, RenderTarget::Print, abortCookie, progressCb, pd.mirror);
            } else {
                PrintPageInBands(engine, hdc, (int)pageNo, layout.zoom, layout.rotation, mediabox, layout.offset,
                                 nullptr, RenderTarget::Print, abortCookie, progressCb, pd.mirror);
            }

            res = EndPage(hdc);
            bool wasCanceled = WasCanceled(progressCb);
            if (res <= 0 || wasCanceled) {
                logf("PrintToDevice: EndPage() failed with %d or wasCanceled: %d\n", res, (int)wasCanceled);
                AbortDoc(hdc);
                return false;
            }
            current++;
        }
    }

    res = EndDoc(hdc);
    if (res <= 0) {
        logf("PrintToDevice: EndDoc() failed with %d\n", res);
        return false;
    }
    logf("PrintToDevice: finished ok\n");
    return true;
}

struct UpdatePrintProgressData {
    NotificationWnd* wnd;
    int current;
    int total;
};

static void UpdatePrintProgress(UpdatePrintProgressData* d) {
    int perc = CalcPerc(d->current, d->total);
    TempStr msg = fmt(Tr("Printing page %d of %d...").s, d->current, d->total);
    UpdateNotificationProgress(d->wnd, msg, perc);
    delete d;
}

class PrintThreadData {
  public:
    Mutex wndLock;
    NotificationWnd* wnd = nullptr;
    AbortCookieManager cookie;
    // set on the UI thread, read by the print thread
    AtomicBool isCanceled = 0;
    MainWindow* win = nullptr;

    PrintData* data = nullptr;
    ThreadHandle thread = nullptr; // close the print thread handle after execution

    // called when printing has been canceled
    void OnNotifClosed(NotificationClosedEvent*) { RemovePrintNotification(); }

    void RemovePrintNotification() {
        AtomicBoolSet(&isCanceled, true);
        cookie.Abort();
        NotificationWnd* notif = nullptr;
        {
            ScopedMutex scope(&wndLock);
            notif = this->wnd;
            this->wnd = nullptr;
        }
        if (notif && IsMainWindowValid(win)) {
            RemoveNotification(notif);
        }
    }

    PrintThreadData(MainWindow* win, PrintData* data) {
        this->win = win;
        this->data = data;
        NotificationCreateArgs args;
        SetNotifWindow(args, win);
        args.timeoutMs = 0;
        auto fn = MkMethod1<PrintThreadData, NotificationClosedEvent*, &PrintThreadData::OnNotifClosed>(this);
        args.onClosed = fn;
        // don't use a groupId for this notification so that
        // multiple printing notifications could coexist between tabs
        args.groupId = nullptr;
        this->wnd = ShowNotification(args);
    }
    PrintThreadData(PrintThreadData const&) = delete;
    PrintThreadData& operator=(PrintThreadData const&) = delete;

    ~PrintThreadData() {
        SafeCloseThreadHandle(&thread);
        delete data;
        RemovePrintNotification();
    }

    void UpdateProgress(int current, int total) {
        NotificationWnd* notif = nullptr;
        {
            ScopedMutex scope(&wndLock);
            notif = wnd;
        }
        if (!notif) {
            return;
        }
        auto* data = new UpdatePrintProgressData;
        data->wnd = notif;
        data->current = current;
        data->total = total;
        auto fn = MkFunc0<UpdatePrintProgressData>(UpdatePrintProgress, data);
        uitask::Post(fn, nullptr);
    }

    bool WasCanceled() {
        return AtomicBoolGet(&isCanceled) || !IsMainWindowValidAndNotClosing(win) || AtomicBoolGet(&win->printCanceled);
    }
};

struct DeletePrinterThreadData {
    MainWindow* win;
    PrintThreadData* threadData;
};

static void DeletePrinterThread(DeletePrinterThreadData* d) {
    auto* win = d->win;
    if (IsMainWindowValid(win) && d->threadData->thread == win->printThread) {
        win->printThread = nullptr;
    }
    delete d->threadData;
    delete d;
}

static void PrintThread(PrintThreadData* ptd) {
    MainWindow* win = ptd->win;
    PrintData* pd = ptd->data;
    pd->progressCb = MkFunc1<PrintThreadData, ProgressUpdateData*>(ForwardProgress<PrintThreadData>, ptd);
    ;
    pd->abortCookie = &ptd->cookie;
    PrintToDevice(*pd);

    auto* data = new DeletePrinterThreadData;
    data->win = win;
    data->threadData = ptd;
    auto fn = MkFunc0<DeletePrinterThreadData>(DeletePrinterThread, data);
    uitask::Post(fn, "PrintDeleteThread");
}

static void PrintToDeviceOnThread(MainWindow* win, PrintData* data) {
    AbortPrinting(win);
    PrintThreadData* threadData = new PrintThreadData(win, data);
    win->printThread = nullptr;
    auto fn = MkFunc0(PrintThread, threadData);
    win->printThread = StartThread(fn, StrL("PrintThread"));
    if (!win->printThread) {
        // the thread would have freed it and dropped its progress notification
        logf("PrintToDeviceOnThread: couldn't start the print thread\n");
        delete threadData;
        return;
    }
    // read by DeletePrinterThread, which the thread posts to this (UI) thread,
    // so it runs after this
    threadData->thread = win->printThread;
}

void AbortPrinting(MainWindow* win) {
    if (win->printThread) {
        AtomicBoolSet(&win->printCanceled, true);
        WaitForSingleObject(win->printThread, INFINITE);
    }
    AtomicBoolSet(&win->printCanceled, false);
}

static HGLOBAL GlobalMemDup(const void* data, size_t n) {
    HGLOBAL hGlobal = GlobalAlloc(GMEM_MOVEABLE, n);
    if (!hGlobal) {
        return nullptr;
    }

    void* globalData = GlobalLock(hGlobal);
    if (!globalData) {
        GlobalFree(hGlobal);
        return nullptr;
    }

    memcpy(globalData, data, n);
    GlobalUnlock(hGlobal);
    return hGlobal;
}

// Build a DEVNAMES handle for the given device (printer) name. PrintDlgEx wants
// hDevMode and hDevNames to be a consistent pair; passing hDevMode alone makes
// COMDLG32 GlobalLock the missing (null) hDevNames, which is harmless normally
// but crashes under ASan's GlobalLock interceptor. The offsets are in WCHARs
// from the start of the structure; PrintDlgEx overwrites this on return, so the
// driver/output hints just need to be present, not exact.
static HGLOBAL GlobalMemDevNames(const WCHAR* device) {
    const WCHAR* driver = L"winspool";
    const WCHAR* output = L"";
    size_t headerW = sizeof(DEVNAMES) / sizeof(WCHAR);
    size_t driverLen = wcslen(driver);
    size_t deviceLen = wcslen(device);
    size_t outputLen = wcslen(output);
    size_t total = headerW + (driverLen + 1) + (deviceLen + 1) + (outputLen + 1);
    HGLOBAL hGlobal = GlobalAlloc(GMEM_MOVEABLE | GMEM_ZEROINIT, total * sizeof(WCHAR));
    if (!hGlobal) {
        return nullptr;
    }
    auto* dn = (DEVNAMES*)GlobalLock(hGlobal);
    if (!dn) {
        GlobalFree(hGlobal);
        return nullptr;
    }
    auto* base = (WCHAR*)dn;
    size_t off = headerW;
    dn->wDriverOffset = (WORD)off;
    memcpy(base + off, driver, (driverLen + 1) * sizeof(WCHAR));
    off += driverLen + 1;
    dn->wDeviceOffset = (WORD)off;
    memcpy(base + off, device, (deviceLen + 1) * sizeof(WCHAR));
    off += deviceLen + 1;
    dn->wOutputOffset = (WORD)off;
    memcpy(base + off, output, (outputLen + 1) * sizeof(WCHAR));
    dn->wDefault = 0;
    GlobalUnlock(hGlobal);
    return hGlobal;
}

// the PrinterDefaults.Collate setting (issue #1558).
// returns 1 to force collate, 0 to force no-collate, -1 to leave the driver default
static int CollateDefaultPref() {
    Str s = gSettings->printerDefaults.collate;
    if (str::EqI(s, StrL("collate"))) {
        return 1;
    }
    if (str::EqI(s, StrL("nocollate"))) {
        return 0;
    }
    return -1;
}

// The PrinterUI setting. Empty and "auto" take SumatraPDF's own print dialog
// (with a live preview and a System Dialog button for the classic one).
// "modern" takes the Windows 11 dialog where it's available and SumatraPDF's
// own everywhere else. "classic" always takes the classic dialog: its
// Preferences button opens the printer driver's own property sheet, as
// SumatraPDF's Properties button does; the modern dialog has no way to show
// that sheet (discussion #6202).
static bool PrinterUIWantsModern() {
    if (!gSettings) {
        return false;
    }
    return str::EqI(gSettings->printerUI, StrL("modern"));
}

static bool PrinterUIWantsClassic() {
    if (!gSettings) {
        return false;
    }
    return str::EqI(gSettings->printerUI, StrL("classic"));
}

// apply a collate preference (1 = collate, 0 = no-collate) to a DEVMODE handle
static void SetDevModeCollate(HGLOBAL hDevMode, int collate) {
    if (!hDevMode || collate < 0) {
        return;
    }
    DEVMODEW* dm = (DEVMODEW*)GlobalLock(hDevMode);
    if (dm) {
        dm->dmCollate = collate ? DMCOLLATE_TRUE : DMCOLLATE_FALSE;
        dm->dmFields |= DM_COLLATE;
        GlobalUnlock(hDevMode);
    }
}

// PD_USEDEVMODECOPIESANDCOLLATE makes PrintDlgEx ignore PRINTDLGEX::nCopies.
// Reset the DEVMODE value so a previous print job's copy count doesn't carry
// over to the next dialog (issue #5981).
static void SetDevModeCopies(HGLOBAL hDevMode, short copies) {
    if (!hDevMode) {
        return;
    }
    DEVMODEW* dm = (DEVMODEW*)GlobalLock(hDevMode);
    if (dm) {
        dm->dmCopies = copies;
        dm->dmFields |= DM_COPIES;
        GlobalUnlock(hDevMode);
    }
}

#ifndef ID_APPLY_NOW
constexpr int ID_APPLY_NOW = 0x3021;
#endif

static INT_PTR CALLBACK Sheet_Print_Advanced_Proc(HWND hDlg, UINT msg, WPARAM wp, LPARAM lp) {
    Print_Advanced_Data* data;

    switch (msg) {
        //[ ACCESSKEY_GROUP Advanced Print Tab
        case WM_INITDIALOG:
            data = (Print_Advanced_Data*)((PROPSHEETPAGE*)lp)->lParam;
            SetWindowLongPtr(hDlg, GWLP_USERDATA, (LONG_PTR)data);
            PrintAdvancedInitDlg(hDlg);
            HwndSetDlgItemText(hDlg, IDC_SECTION_PRINT_RANGE, Tr("Print range"));
            HwndSetDlgItemText(hDlg, IDC_PRINT_RANGE_ALL, Tr("&All selected pages"));
            HwndSetDlgItemText(hDlg, IDC_PRINT_RANGE_EVEN, Tr("&Even pages only"));
            HwndSetDlgItemText(hDlg, IDC_PRINT_RANGE_ODD, Tr("&Odd pages only"));
            HwndSetDlgItemText(hDlg, IDC_SECTION_PRINT_SCALE, Tr("Page scaling"));
            HwndSetDlgItemText(hDlg, IDC_PRINT_SCALE_SHRINK, Tr("&Shrink pages to printable area"));
            HwndSetDlgItemText(hDlg, IDC_PRINT_SCALE_FIT, Tr("&Fit pages to printable area"));
            HwndSetDlgItemText(hDlg, IDC_PRINT_SCALE_STRETCH, Tr("S&tretch pages to fill paper"));
            HwndSetDlgItemText(hDlg, IDC_PRINT_SCALE_NONE, Tr("A&ctual size (1:1)"));
            HwndSetDlgItemText(hDlg, IDC_PRINT_CENTER_HORIZONTALLY, Tr("Center page hori&zontally on the paper"));
            HwndSetDlgItemText(hDlg, IDC_PRINT_PAPER_SOURCE_BY_SIZE, Tr("Choose &paper source by document page size"));
            HwndSetDlgItemText(hDlg, IDC_PRINT_PER_PAGE_PAPER_SIZE,
                               Tr("Print each page at its &document page size (mixed sizes)"));
            HwndSetDlgItemText(hDlg, IDC_PRINT_AUTO_ROTATE, Tr("Rotate &wide pages to fit the paper"));
            HwndSetDlgItemText(hDlg, IDC_PRINT_ROTATE_LABEL, Tr("&Rotate printout:"));
            {
                HWND hwndCb = GetDlgItem(hDlg, IDC_PRINT_ROTATE);
                CbAddString(hwndCb, Tr("None"));
                CbAddString(hwndCb, StrL("90°"));
                CbAddString(hwndCb, StrL("180°"));
                CbAddString(hwndCb, StrL("270°"));
                int rotIdx = (data->extraRotation / 90) % 4;
                CbSetCurrentSelection(hwndCb, rotIdx);
            }
            // Auto: the printer's orientation; the others force it (#6589)
            HwndSetDlgItemText(hDlg, IDC_PRINT_ORIENTATION_LABEL, Tr("Orientation:"));
            {
                HWND hwndCb = GetDlgItem(hDlg, IDC_PRINT_ORIENTATION);
                CbAddString(hwndCb, Tr("Automatic"));
                CbAddString(hwndCb, Tr("Portrait"));
                CbAddString(hwndCb, Tr("Landscape"));
                CbSetCurrentSelection(hwndCb, (int)data->rotation);
            }

            {
                int rangeId = IDC_PRINT_RANGE_ALL;
                if (data->range == PrintRangeAdv::Even) {
                    rangeId = IDC_PRINT_RANGE_EVEN;
                } else if (data->range == PrintRangeAdv::Odd) {
                    rangeId = IDC_PRINT_RANGE_ODD;
                }
                CheckRadioButton(hDlg, IDC_PRINT_RANGE_ALL, IDC_PRINT_RANGE_ODD, rangeId);
            }
            {
                int scaleId = IDC_PRINT_SCALE_NONE;
                if (data->scale == PrintScaleAdv::Fit) {
                    scaleId = IDC_PRINT_SCALE_FIT;
                } else if (data->scale == PrintScaleAdv::Stretch) {
                    scaleId = IDC_PRINT_SCALE_STRETCH;
                } else if (data->scale == PrintScaleAdv::Shrink) {
                    scaleId = IDC_PRINT_SCALE_SHRINK;
                }
                CheckRadioButton(hDlg, IDC_PRINT_SCALE_SHRINK, IDC_PRINT_SCALE_STRETCH, scaleId);
            }

            CheckDlgButton(hDlg, IDC_PRINT_CENTER_HORIZONTALLY, data->centerHorizontally ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hDlg, IDC_PRINT_PAPER_SOURCE_BY_SIZE,
                           data->paperSourceByPageSize ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hDlg, IDC_PRINT_PER_PAGE_PAPER_SIZE, data->perPagePaperSize ? BST_CHECKED : BST_UNCHECKED);
            CheckDlgButton(hDlg, IDC_PRINT_AUTO_ROTATE, data->autoRotate ? BST_CHECKED : BST_UNCHECKED);

            return FALSE;
            //] ACCESSKEY_GROUP Advanced Print Tab

        case WM_NOTIFY:
            if (((LPNMHDR)lp)->code == PSN_APPLY) {
                data = (Print_Advanced_Data*)GetWindowLongPtr(hDlg, GWLP_USERDATA);
                if (IsDlgButtonChecked(hDlg, IDC_PRINT_RANGE_EVEN)) {
                    data->range = PrintRangeAdv::Even;
                } else if (IsDlgButtonChecked(hDlg, IDC_PRINT_RANGE_ODD)) {
                    data->range = PrintRangeAdv::Odd;
                } else {
                    data->range = PrintRangeAdv::All;
                }
                if (IsDlgButtonChecked(hDlg, IDC_PRINT_SCALE_FIT)) {
                    data->scale = PrintScaleAdv::Fit;
                } else if (IsDlgButtonChecked(hDlg, IDC_PRINT_SCALE_STRETCH)) {
                    data->scale = PrintScaleAdv::Stretch;
                } else if (IsDlgButtonChecked(hDlg, IDC_PRINT_SCALE_SHRINK)) {
                    data->scale = PrintScaleAdv::Shrink;
                } else {
                    data->scale = PrintScaleAdv::None;
                }
                data->centerHorizontally = IsDlgButtonChecked(hDlg, IDC_PRINT_CENTER_HORIZONTALLY) != 0;
                data->paperSourceByPageSize = IsDlgButtonChecked(hDlg, IDC_PRINT_PAPER_SOURCE_BY_SIZE) != 0;
                data->perPagePaperSize = IsDlgButtonChecked(hDlg, IDC_PRINT_PER_PAGE_PAPER_SIZE) != 0;
                data->autoRotate = IsDlgButtonChecked(hDlg, IDC_PRINT_AUTO_ROTATE) != 0;
                int rotIdx = (int)SendDlgItemMessage(hDlg, IDC_PRINT_ROTATE, CB_GETCURSEL, 0, 0);
                data->extraRotation = rotIdx > 0 ? rotIdx * 90 : 0;
                int orientIdx = (int)SendDlgItemMessage(hDlg, IDC_PRINT_ORIENTATION, CB_GETCURSEL, 0, 0);
                if (orientIdx == (int)PrintRotationAdv::Portrait) {
                    data->rotation = PrintRotationAdv::Portrait;
                } else if (orientIdx == (int)PrintRotationAdv::Landscape) {
                    data->rotation = PrintRotationAdv::Landscape;
                } else {
                    data->rotation = PrintRotationAdv::Auto;
                }
                return TRUE;
            }
            break;

        case WM_COMMAND:
            switch (LOWORD(wp)) {
                case IDC_PRINT_RANGE_ALL:
                case IDC_PRINT_RANGE_EVEN:
                case IDC_PRINT_RANGE_ODD:
                case IDC_PRINT_SCALE_SHRINK:
                case IDC_PRINT_SCALE_FIT:
                case IDC_PRINT_SCALE_STRETCH:
                case IDC_PRINT_SCALE_NONE:
                case IDC_PRINT_CENTER_HORIZONTALLY:
                case IDC_PRINT_PAPER_SOURCE_BY_SIZE:
                case IDC_PRINT_PER_PAGE_PAPER_SIZE:
                case IDC_PRINT_AUTO_ROTATE: {
                    HWND hApplyButton = GetDlgItem(GetParent(hDlg), ID_APPLY_NOW);
                    EnableWindow(hApplyButton, TRUE);
                } break;
                case IDC_PRINT_ROTATE:
                case IDC_PRINT_ORIENTATION:
                    if (HIWORD(wp) == CBN_SELCHANGE) {
                        EnableWindow(GetDlgItem(GetParent(hDlg), ID_APPLY_NOW), TRUE);
                    }
                    break;
            }
    }
    return FALSE;
}

// the dialog template comes from the app (PrintAdvancedSetPage)
static HPROPSHEETPAGE CreatePrintAdvancedPropSheet(Print_Advanced_Data* data) {
    PROPSHEETPAGE psp{};

    psp.dwSize = sizeof(PROPSHEETPAGE);
    psp.dwFlags = PSP_USETITLE | PSP_PREMATURE;
    psp.pfnDlgProc = Sheet_Print_Advanced_Proc;
    psp.lParam = (LPARAM)data;
    auto s = Tr("Advanced");
    psp.pszTitle = CWStrTemp(s);
    PrintAdvancedSetPage(&psp);

    return CreatePropertySheetPage(&psp);
}

enum {
    MAXPAGERANGES = 10
};
// Remember printer settings for this process.
static ScopedMem<DEVMODE> defaultDevMode;
static PrintScaleAdv defaultScaleAdv = PrintScaleAdv::Shrink;
static bool hasDefaults = false;

static void PrintCurrentFileCont(MainWindow* win, bool waitForCompletion, bool selectionByDefault, PrintUI ui);

static void PrintWarning(MainWindow* win, Str msg, Str title) {
#if defined(SUMATRA_NG)
    MessageBoxWarning(win, msg, title);
#else
    MessageBoxWarning(MainWindowHwnd(win), msg, title);
#endif
}

// --- SumatraPDF's print dialog ---
//
// One window, like Acrobat's: printer, copies, pages, page sizing and
// orientation on the left, a live preview of the current sheet on the right.
// The preview shows the document page where it lands on the paper and a frame
// around what the printer prints (its printable area); what's outside the
// frame is dimmed and doesn't get printed. The frame can be dragged to move
// what gets printed, and resized by its corners (keeping the paper's
// proportions) to scale it; both turn into Custom scale. Double-clicking the
// frame goes back to Fit.
//
// Pages are laid out by the same code as PrintToDevice (GetPrintGeometry,
// CalculatePrintPageLayout, PrintPageInBands), so the preview is what the
// printer gets. The classic PrintDlgEx stays one click away (System Dialog),
// as does the Windows 11 one (PrinterUI = modern).

enum class PrintDlgResult {
    Cancel,
    Print,
    SystemDialog,
};

enum class PrintScaleChoice {
    Fit,
    Actual,
    Shrink,
    Stretch,
    Custom,
};

// the printer last picked in this session: DEVMODE's dmDeviceName is cut to
// 31 characters, so the dialog can't take the name from defaultDevMode
static Str gLastPrinterName;
// what else the dialog remembers for the rest of the session
static bool gPdHasLast = false;
static PrintScaleChoice gPdLastScale = PrintScaleChoice::Shrink;
static float gPdLastCustomScale = 100.f;
static float gPdLastOffsetX = 0;
static float gPdLastOffsetY = 0;
static PrintRotationAdv gPdLastOrientation = PrintRotationAdv::Auto;

static void SetLastPrinterName(Str name) {
    str::Free(gLastPrinterName);
    gLastPrinterName = str::Dup(name);
}

enum {
    kPdPrint = IDOK,
    kPdCancel = IDCANCEL,
    kPdPrinter = 300,
    kPdProperties,
    kPdCopies,
    kPdCopiesSpin,
    kPdCollate,
    kPdAll,
    kPdCurrent,
    kPdSelection,
    kPdPages,
    kPdPagesEdit,
    kPdSubset,
    kPdFit,
    kPdActual,
    kPdShrink,
    kPdStretch,
    kPdCustom,
    kPdCustomEdit,
    kPdOrientAuto,
    kPdOrientPortrait,
    kPdOrientLandscape,
    kPdPrev,
    kPdNext,
    kPdSystem,
    kPdStatic,
};

// typing in an edit box updates the preview after a pause
constexpr UINT_PTR kPdTimerUpdate = 1;
constexpr UINT kPdUpdateDelayMs = 350;
constexpr float kPdMinScale = 1.f;
constexpr float kPdMaxScale = 1000.f;

static const WCHAR* kPrintDlgClassName = L"SUMATRA_PDF_PRINT_DIALOG";

enum class FrameDrag {
    None,
    Move,
    ResizeTL,
    ResizeTR,
    ResizeBL,
    ResizeBR,
};

struct SumatraPrintDlg {
    MainWindow* win = nullptr;
    HWND hwnd = nullptr;
    HWND hwndOwner = nullptr;
    // the job being set up: owns its engine (a clone) and printer; when the user
    // prints, it goes to the print thread as it is
    PrintData* pd = nullptr;
    int nPages = 0;
    int currentPage = 1;
    bool hasSelection = false;
    Vec<SelectionOnPage> tabSel;
    StrVec printerNames;
    // the printer's own orientation (DMORIENT_*), what Automatic goes back to
    short baseOrientation = DMORIENT_PORTRAIT;
    // custom offsets of the print area, kept while the scale is Custom
    float customOffsetX = 0;
    float customOffsetY = 0;
    // set while the dialog writes into an edit box itself
    bool ignoreEdits = false;
    bool settingsOk = true;
    TempStr error;

    HWND cbPrinter = nullptr;
    HWND btnProps = nullptr;
    HWND edCopies = nullptr;
    HWND spinCopies = nullptr;
    HWND chkCollate = nullptr;
    HWND rbAll = nullptr;
    HWND rbCurrent = nullptr;
    HWND rbSelection = nullptr;
    HWND rbPages = nullptr;
    HWND edPages = nullptr;
    HWND cbSubset = nullptr;
    HWND rbFit = nullptr;
    HWND rbActual = nullptr;
    HWND rbShrink = nullptr;
    HWND rbStretch = nullptr;
    HWND rbCustom = nullptr;
    HWND edCustom = nullptr;
    HWND rbOrientAuto = nullptr;
    HWND rbOrientPortrait = nullptr;
    HWND rbOrientLandscape = nullptr;
    HWND btnPrev = nullptr;
    HWND btnNext = nullptr;
    HWND btnSystem = nullptr;
    HWND btnPrint = nullptr;
    HWND btnCancel = nullptr;
    HWND lblPrinter = nullptr;
    HWND lblCopies = nullptr;
    HWND lblSubset = nullptr;
    HWND lblPercent = nullptr;
    HWND lblDoc = nullptr;
    HWND lblPaper = nullptr;
    HWND lblSheet = nullptr;
    HWND lblHint = nullptr;
    HWND grpPages = nullptr;
    HWND grpScale = nullptr;
    HWND grpOrient = nullptr;
    HFONT font = nullptr;
    int dpi = 96;

    // the preview
    Vec<int> sheets; // document page number of each sheet the printer prints
    int curr = 0;
    PrintGeometry* geoms = nullptr; // per sheet when each page has its own paper size
    bool* hasGeom = nullptr;
    int nGeoms = 0;
    float fileDPI = 96.f;
    Rect panel; // client coordinates

    // the current sheet in device pixels, relative to the printable area's top-left
    bool layoutOk = false;
    PrintGeometry geom;
    PrintPageLayout layout;
    float selZoom = 0;
    RectF devPage;
    RectF devPrintable;
    RectF devPaper;

    // device pixels -> client pixels
    bool viewOk = false;
    float viewK = 1.f;
    float viewX = 0;
    float viewY = 0;

    // the panel with the page drawn on it, without the frame
    HBITMAP pageBmp = nullptr;
    bool pageBmpOk = false;

    FrameDrag drag = FrameDrag::None;
    Point dragStart;
    RectF dragFrame0;
    RectF dragFrame;
    int wheelDelta = 0;

    bool done = false;
    PrintDlgResult result = PrintDlgResult::Cancel;

    SumatraPrintDlg() = default;
    SumatraPrintDlg(SumatraPrintDlg const&) = delete;
    SumatraPrintDlg& operator=(SumatraPrintDlg const&) = delete;

    ~SumatraPrintDlg() {
        if (pageBmp) {
            DeleteObject(pageBmp);
        }
        if (font) {
            DeleteObject(font);
        }
        delete[] geoms;
        delete[] hasGeom;
        delete pd;
    }
};

// the sheets PrintToDevice prints, in the order it prints them
static void CollectPrintedSheets(const PrintData& pd, Vec<int>& sheets) {
    EngineBase& engine = *pd.engine;
    int nPages = engine.PageCount();
    if (len(pd.sel) > 0) {
        for (int pageNo = 1; pageNo <= nPages; pageNo++) {
            if (!BoundSelectionOnPage(pd.sel, pageNo).IsEmpty()) {
                VecAppend(sheets, pageNo);
            }
        }
        return;
    }
    Vec<PRINTPAGERANGE> ranges = ClampPageRanges(pd.ranges, nPages);
    for (int i = 0; i < len(ranges); i++) {
        int dir = ranges[i].nFromPage > ranges[i].nToPage ? -1 : 1;
        for (DWORD pageNo = ranges[i].nFromPage; pageNo != ranges[i].nToPage + dir; pageNo += dir) {
            if (!SkipPageForRange(pd.advData.range, pageNo)) {
                VecAppend(sheets, (int)pageNo);
            }
        }
    }
}

// "1-3, 5, 8-" (8 to the end), "-4" (1 to 4) and "9-7" (backwards)
static bool ParsePrintPageRanges(Str s, int nPages, Vec<PRINTPAGERANGE>& res) {
    VecClear(res);
    const char* p = s.s;
    const char* end = s.s + s.len;
    auto skipSpaces = [&] {
        while (p < end && (*p == ' ' || *p == '\t')) {
            p++;
        }
    };
    auto parseNum = [&](int& n) -> bool {
        skipSpaces();
        if (p >= end || *p < '0' || *p > '9') {
            return false;
        }
        n = 0;
        while (p < end && *p >= '0' && *p <= '9') {
            n = n * 10 + (*p - '0');
            if (n > 1000000) {
                return false;
            }
            p++;
        }
        return true;
    };
    while (true) {
        skipSpaces();
        if (p >= end) {
            break;
        }
        int from = 0;
        int to = 0;
        bool hasFrom = parseNum(from);
        skipSpaces();
        if (p < end && *p == '-') {
            p++;
            if (!parseNum(to)) {
                to = nPages;
            }
            if (!hasFrom) {
                from = 1;
            }
        } else {
            if (!hasFrom) {
                return false;
            }
            to = from;
        }
        if (from < 1 || to < 1 || from > nPages || to > nPages) {
            return false;
        }
        PRINTPAGERANGE pr = {(DWORD)from, (DWORD)to};
        VecAppend(res, pr);
        skipSpaces();
        if (p < end) {
            if (*p != ',' && *p != ';') {
                return false;
            }
            p++;
        }
    }
    return len(res) > 0;
}

static bool IsChecked(HWND hwnd) {
    return SendMessageW(hwnd, BM_GETCHECK, 0, 0) == BST_CHECKED;
}

static void SetChecked(HWND hwnd, bool checked) {
    SendMessageW(hwnd, BM_SETCHECK, checked ? BST_CHECKED : BST_UNCHECKED, 0);
}

static int PdS(SumatraPrintDlg* d, int n) {
    return DpiScaleByDpi(d->dpi, n);
}

static void PdResetGeometry(SumatraPrintDlg* d) {
    delete[] d->geoms;
    delete[] d->hasGeom;
    d->geoms = nullptr;
    d->hasGeom = nullptr;
    d->nGeoms = 0;
}

static void PdInvalidatePreview(SumatraPrintDlg* d) {
    d->layoutOk = false;
    d->viewOk = false;
    d->pageBmpOk = false;
    if (d->hwnd) {
        RECT rc = {d->panel.x, d->panel.y, d->panel.x + d->panel.dx, d->panel.y + d->panel.dy};
        InvalidateRect(d->hwnd, &rc, FALSE);
    }
}

static const PrintGeometry& PdGeometry(SumatraPrintDlg* d, int sheetIdx) {
    const PrintData& pd = *d->pd;
    bool perPage = pd.advData.perPagePaperSize && pd.printer->devMode && len(pd.sel) == 0;
    if (!d->geoms) {
        d->nGeoms = std::max(1, len(d->sheets));
        d->geoms = new PrintGeometry[d->nGeoms];
        d->hasGeom = new bool[d->nGeoms]();
    }
    int idx = perPage ? limitValue(sheetIdx, 0, d->nGeoms - 1) : 0;
    if (d->hasGeom[idx]) {
        return d->geoms[idx];
    }
    DEVMODEW* devMode = pd.printer->devMode;
    DEVMODEW* dmCopy = nullptr;
    if (perPage && len(d->sheets) > 0) {
        // as PrintToDevice does before each page of a mixed page size document
        dmCopy = (DEVMODEW*)MemDup(nullptr, devMode, (size_t)(devMode->dmSize + devMode->dmDriverExtra));
        SetDevModePaperSizeForPage(dmCopy, pd.engine, d->sheets[idx]);
        devMode = dmCopy;
    }
    // an information context: the printer's geometry, without starting a job
    HDC hdc = CreateICW(nullptr, CWStrTemp(pd.printer->name), nullptr, devMode);
    if (!hdc) {
        logf("SumatraPrintDlg: CreateICW('%s') failed, err=%u\n", pd.printer->name, GetLastError());
    }
    d->geoms[idx] = GetPrintGeometry(hdc, devMode, pd.advData, d->fileDPI, pd.printer->name);
    d->hasGeom[idx] = true;
    if (hdc) {
        DeleteDC(hdc);
    }
    free(dmCopy);
    return d->geoms[idx];
}

// where the current sheet's page, printable area and paper are, in device
// pixels relative to the printable area's top-left (a printer DC's origin)
static bool PdComputeLayout(SumatraPrintDlg* d) {
    if (d->layoutOk) {
        return true;
    }
    if (!d->settingsOk || len(d->sheets) == 0) {
        return false;
    }
    const PrintData& pd = *d->pd;
    EngineBase& engine = *pd.engine;
    int pageNo = d->sheets[d->curr];
    d->geom = PdGeometry(d, d->curr);
    const PrintGeometry& g = d->geom;
    d->devPrintable = RectF(0, 0, (float)g.printable.dx, (float)g.printable.dy);
    d->devPaper = RectF((float)-g.printable.x, (float)-g.printable.y, (float)g.paperSize.dx, (float)g.paperSize.dy);

    if (len(pd.sel) > 0) {
        RectF bounds = BoundSelectionOnPage(pd.sel, pageNo);
        float zoom = CalcSelectionPrintZoom(bounds, g.printable, g.dpiFactor, pd.advData);
        zoom = SanitizePrintZoom(zoom, g.dpiFactor, StrL("dialog selection"), g.paperSize, g.printable, g.dpiX, g.dpiY,
                                 d->fileDPI, g.dpiFactor, pd.printer->name);
        d->selZoom = zoom;
        RectF u;
        for (int i = 0; i < len(pd.sel); i++) {
            if (pd.sel[i].pageNo != pageNo) {
                continue;
            }
            const RectF& clip = pd.sel[i].rect;
            Point off = CalcSelectionPrintOffset(clip, bounds, zoom, g.printable, pd.advData);
            SizeF sz = engine.Transform(clip, pageNo, zoom, pd.rotation).Size();
            u = u.Union(RectF((float)off.x, (float)off.y, sz.dx, sz.dy));
        }
        d->devPage = u;
    } else {
        d->layout = CalculatePrintPageLayout(engine, pageNo, pd.advData, g.paperSize, g.printable, g.dpiX, g.dpiY,
                                             g.portrait, pd.printer->name);
        if (d->layout.isStretch) {
            Rect s = d->layout.stretch;
            d->devPage = RectF((float)s.x, (float)s.y, (float)s.dx, (float)s.dy);
        } else {
            RectF mediabox = engine.PageMediabox(pageNo);
            SizeF sz = engine.Transform(mediabox, pageNo, d->layout.zoom, d->layout.rotation).Size();
            d->devPage = RectF((float)d->layout.offset.x, (float)d->layout.offset.y, sz.dx, sz.dy);
        }
    }
    d->layoutOk = true;
    return true;
}

// fit the paper and the page into the panel
static void PdComputeView(SumatraPrintDlg* d) {
    if (d->viewOk || !PdComputeLayout(d)) {
        return;
    }
    RectF bbox = d->devPaper.Union(d->devPage);
    int margin = PdS(d, 14);
    float availDx = (float)std::max(1, d->panel.dx - 2 * margin);
    float availDy = (float)std::max(1, d->panel.dy - 2 * margin);
    float k = std::min(availDx / std::max(1.f, bbox.dx), availDy / std::max(1.f, bbox.dy));
    if (!(k > 0) || !isfinite(k)) {
        k = 0.01f;
    }
    d->viewK = k;
    d->viewX = (float)d->panel.x + (float)d->panel.dx / 2.f - (bbox.x + bbox.dx / 2.f) * k;
    d->viewY = (float)d->panel.y + (float)d->panel.dy / 2.f - (bbox.y + bbox.dy / 2.f) * k;
    d->viewOk = true;
}

static RectF PdToScreen(SumatraPrintDlg* d, RectF r) {
    return RectF(d->viewX + r.x * d->viewK, d->viewY + r.y * d->viewK, r.dx * d->viewK, r.dy * d->viewK);
}

static RECT PdRoundRect(RectF r) {
    RECT rc = {(LONG)lroundf(r.x), (LONG)lroundf(r.y), (LONG)lroundf(r.x + r.dx), (LONG)lroundf(r.y + r.dy)};
    return rc;
}

// the frame (the printable area) on screen, and the paper that goes with it
static RectF PdFrameOnScreen(SumatraPrintDlg* d) {
    if (d->drag != FrameDrag::None) {
        return d->dragFrame;
    }
    return PdToScreen(d, d->devPrintable);
}

static RectF PdPaperOnScreen(SumatraPrintDlg* d, RectF frame) {
    float k = frame.dx / std::max(1.f, d->devPrintable.dx);
    return RectF(frame.x + d->devPaper.x * k, frame.y + d->devPaper.y * k, d->devPaper.dx * k, d->devPaper.dy * k);
}

static void PdRenderPage(SumatraPrintDlg* d, HDC hdcWnd) {
    if (d->pageBmp) {
        DeleteObject(d->pageBmp);
        d->pageBmp = nullptr;
    }
    d->pageBmpOk = true;
    int dx = std::max(1, d->panel.dx);
    int dy = std::max(1, d->panel.dy);
    d->pageBmp = CreateCompatibleBitmap(hdcWnd, dx, dy);
    if (!d->pageBmp) {
        return;
    }
    HDC hdc = CreateCompatibleDC(hdcWnd);
    HGDIOBJ old = SelectObject(hdc, d->pageBmp);
    RECT rc = {0, 0, dx, dy};
    HBRUSH bg = CreateSolidBrush(RGB(0xb8, 0xb8, 0xb8));
    FillRect(hdc, &rc, bg);
    DeleteObject(bg);

    PdComputeView(d);
    if (d->viewOk) {
        HCURSOR oldCursor = SetCursor(LoadCursor(nullptr, IDC_WAIT));
        const PrintData& pd = *d->pd;
        EngineBase& engine = *pd.engine;
        int pageNo = d->sheets[d->curr];
        float k = d->viewK;
        int saved = SaveDC(hdc);
        // device pixel (0, 0), the printable area's top-left, at the view's origin
        SetViewportOrgEx(hdc, (int)lroundf(d->viewX) - d->panel.x, (int)lroundf(d->viewY) - d->panel.y, nullptr);
        SetStretchBltMode(hdc, HALFTONE);
        SetBrushOrgEx(hdc, 0, 0, nullptr);
        ProgressUpdateCb noProgress;
        if (len(pd.sel) > 0) {
            RectF bounds = BoundSelectionOnPage(pd.sel, pageNo);
            for (int i = 0; i < len(pd.sel); i++) {
                if (pd.sel[i].pageNo != pageNo) {
                    continue;
                }
                const RectF& clip = pd.sel[i].rect;
                Point off = CalcSelectionPrintOffset(clip, bounds, d->selZoom, d->geom.printable, pd.advData);
                Point offS((int)lroundf((float)off.x * k), (int)lroundf((float)off.y * k));
                PrintPageInBands(engine, hdc, pageNo, d->selZoom * k, pd.rotation, clip, offS, nullptr,
                                 RenderTarget::Print, nullptr, noProgress, pd.mirror);
            }
        } else {
            RectF mediabox = engine.PageMediabox(pageNo);
            const PrintPageLayout& l = d->layout;
            if (l.isStretch) {
                Rect st((int)lroundf((float)l.stretch.x * k), (int)lroundf((float)l.stretch.y * k),
                        (int)lroundf((float)l.stretch.dx * k), (int)lroundf((float)l.stretch.dy * k));
                PrintPageInBands(engine, hdc, pageNo, l.zoom * k, l.rotation, mediabox, Point(0, 0), &st,
                                 RenderTarget::Print, nullptr, noProgress, pd.mirror);
            } else {
                Point offS((int)lroundf((float)l.offset.x * k), (int)lroundf((float)l.offset.y * k));
                PrintPageInBands(engine, hdc, pageNo, l.zoom * k, l.rotation, mediabox, offS, nullptr,
                                 RenderTarget::Print, nullptr, noProgress, pd.mirror);
            }
        }
        RestoreDC(hdc, saved);
        SetCursor(oldCursor);
    }
    SelectObject(hdc, old);
    DeleteDC(hdc);
}

static bool PdCanDragFrame(SumatraPrintDlg* d) {
    return d->layoutOk && d->viewOk && len(d->pd->sel) == 0;
}

constexpr int kPdHandle = 5; // half the size of a corner handle, in 96 dpi pixels

static void PdPaintPreview(SumatraPrintDlg* d, HDC hdcWnd) {
    Rect pr = d->panel;
    if (pr.dx <= 0 || pr.dy <= 0) {
        return;
    }
    HDC hdc = CreateCompatibleDC(hdcWnd);
    HBITMAP bmp = CreateCompatibleBitmap(hdcWnd, pr.dx, pr.dy);
    HGDIOBJ oldBmp = SelectObject(hdc, bmp);
    // draw in client coordinates
    SetViewportOrgEx(hdc, -pr.x, -pr.y, nullptr);
    RECT rcPanel = {pr.x, pr.y, pr.x + pr.dx, pr.y + pr.dy};

    PdComputeView(d);
    if (!d->viewOk) {
        HBRUSH bg = CreateSolidBrush(RGB(0xb8, 0xb8, 0xb8));
        FillRect(hdc, &rcPanel, bg);
        DeleteObject(bg);
        SetBkMode(hdc, TRANSPARENT);
        SetTextColor(hdc, RGB(0x30, 0x30, 0x30));
        HGDIOBJ oldFont = SelectObject(hdc, d->font);
        Str msg = d->error ? d->error : Tr("Nothing to print");
        DrawTextW(hdc, CWStrTemp(msg), -1, &rcPanel, DT_CENTER | DT_VCENTER | DT_SINGLELINE | DT_NOPREFIX);
        SelectObject(hdc, oldFont);
    } else {
        if (!d->pageBmpOk) {
            PdRenderPage(d, hdcWnd);
        }
        if (d->pageBmp) {
            HDC hdcPage = CreateCompatibleDC(hdcWnd);
            HGDIOBJ old = SelectObject(hdcPage, d->pageBmp);
            BitBlt(hdc, pr.x, pr.y, pr.dx, pr.dy, hdcPage, 0, 0, SRCCOPY);
            SelectObject(hdcPage, old);
            DeleteDC(hdcPage);
        }

        RectF frame = PdFrameOnScreen(d);
        RectF paper = PdPaperOnScreen(d, frame);
        RECT rcFrame = PdRoundRect(frame);
        RECT rcPaper = PdRoundRect(paper);
        RECT rcPage = PdRoundRect(PdToScreen(d, d->devPage));

        // the paper, white where the page doesn't cover it
        // FillRgn takes logical coordinates (client coordinates here)
        HRGN rgnPaper = CreateRectRgnIndirect(&rcPaper);
        HRGN rgnPage = CreateRectRgnIndirect(&rcPage);
        HRGN rgnPanel = CreateRectRgnIndirect(&rcPanel);
        HRGN rgn = CreateRectRgn(0, 0, 0, 0);
        CombineRgn(rgn, rgnPaper, rgnPage, RGN_DIFF);
        FillRgn(hdc, rgn, (HBRUSH)GetStockObject(WHITE_BRUSH));

        // dim everything outside of the frame: it doesn't get printed. A clip
        // region is in device coordinates, which are the bitmap's
        HRGN rgnFrame = CreateRectRgnIndirect(&rcFrame);
        CombineRgn(rgn, rgnPanel, rgnFrame, RGN_DIFF);
        OffsetRgn(rgn, -pr.x, -pr.y);
        SelectClipRgn(hdc, rgn);
        {
            HDC hdcDim = CreateCompatibleDC(hdcWnd);
            HBITMAP dimBmp = CreateCompatibleBitmap(hdcWnd, 1, 1);
            HGDIOBJ oldDim = SelectObject(hdcDim, dimBmp);
            SetPixel(hdcDim, 0, 0, RGB(0x40, 0x40, 0x40));
            BLENDFUNCTION bf = {AC_SRC_OVER, 0, 120, 0};
            AlphaBlend(hdc, pr.x, pr.y, pr.dx, pr.dy, hdcDim, 0, 0, 1, 1, bf);
            SelectObject(hdcDim, oldDim);
            DeleteObject(dimBmp);
            DeleteDC(hdcDim);
        }
        SelectClipRgn(hdc, nullptr);
        DeleteObject(rgnFrame);
        DeleteObject(rgn);
        DeleteObject(rgnPanel);
        DeleteObject(rgnPage);
        DeleteObject(rgnPaper);

        // the paper's edge
        HGDIOBJ oldBrush = SelectObject(hdc, GetStockObject(NULL_BRUSH));
        HPEN penPaper = CreatePen(PS_DOT, 1, RGB(0x50, 0x50, 0x50));
        HGDIOBJ oldPen = SelectObject(hdc, penPaper);
        SetBkMode(hdc, TRANSPARENT);
        Rectangle(hdc, rcPaper.left, rcPaper.top, rcPaper.right, rcPaper.bottom);

        // the frame: what the printer prints
        COLORREF frameCol = RGB(0x00, 0x78, 0xd7);
        HPEN penFrame = CreatePen(PS_SOLID, std::max(2, PdS(d, 2)), frameCol);
        SelectObject(hdc, penFrame);
        Rectangle(hdc, rcFrame.left, rcFrame.top, rcFrame.right, rcFrame.bottom);
        if (PdCanDragFrame(d)) {
            int h = PdS(d, kPdHandle);
            HBRUSH handleBrush = CreateSolidBrush(RGB(0xff, 0xff, 0xff));
            HPEN penHandle = CreatePen(PS_SOLID, 1, frameCol);
            SelectObject(hdc, penHandle);
            SelectObject(hdc, handleBrush);
            POINT corners[4] = {{rcFrame.left, rcFrame.top},
                                {rcFrame.right, rcFrame.top},
                                {rcFrame.left, rcFrame.bottom},
                                {rcFrame.right, rcFrame.bottom}};
            for (POINT c : corners) {
                Rectangle(hdc, c.x - h, c.y - h, c.x + h + 1, c.y + h + 1);
            }
            SelectObject(hdc, GetStockObject(NULL_BRUSH));
            DeleteObject(handleBrush);
            SelectObject(hdc, penFrame);
            DeleteObject(penHandle);
        }
        SelectObject(hdc, oldPen);
        SelectObject(hdc, oldBrush);
        DeleteObject(penFrame);
        DeleteObject(penPaper);
    }

    // a thin border around the panel
    HBRUSH border = CreateSolidBrush(GetSysColor(COLOR_BTNSHADOW));
    FrameRect(hdc, &rcPanel, border);
    DeleteObject(border);

    SetViewportOrgEx(hdc, 0, 0, nullptr);
    BitBlt(hdcWnd, pr.x, pr.y, pr.dx, pr.dy, hdc, 0, 0, SRCCOPY);
    SelectObject(hdc, oldBmp);
    DeleteObject(bmp);
    DeleteDC(hdc);
}

static TempStr PaperFormatNameTemp(SizeF inches) {
    switch (GetPaperFormatFromSizeApprox(inches)) {
        case PaperFormat::A2:
            return str::DupTemp(StrL("A2"));
        case PaperFormat::A3:
            return str::DupTemp(StrL("A3"));
        case PaperFormat::A4:
            return str::DupTemp(StrL("A4"));
        case PaperFormat::A5:
            return str::DupTemp(StrL("A5"));
        case PaperFormat::A6:
            return str::DupTemp(StrL("A6"));
        case PaperFormat::Letter:
            return str::DupTemp(StrL("Letter"));
        case PaperFormat::Legal:
            return str::DupTemp(StrL("Legal"));
        case PaperFormat::Tabloid:
            return str::DupTemp(StrL("Tabloid"));
        case PaperFormat::Statement:
            return str::DupTemp(StrL("Statement"));
        default:
            return {};
    }
}

// the paper's name as the printer driver calls it (e.g. "A4" or "10 x 15 cm"),
// or empty
static TempStr PrinterPaperNameTemp(Printer* printer) {
    DEVMODEW* dm = printer ? printer->devMode : nullptr;
    if (!dm) {
        return {};
    }
    if ((dm->dmFields & DM_PAPERSIZE) && dm->dmPaperSize > 0 && printer->papers) {
        int n = std::min(printer->nPaperSizes, len(printer->paperNames));
        for (int i = 0; i < n; i++) {
            if (printer->papers[i] == (WORD)dm->dmPaperSize) {
                Str name = printer->paperNames[i];
                if (len(name) > 0) {
                    return str::DupTemp(name);
                }
            }
        }
    }
    if ((dm->dmFields & DM_FORMNAME) && dm->dmFormName[0]) {
        return ToUtf8Temp(WStr(dm->dmFormName, (int)wcsnlen(dm->dmFormName, CCHFORMNAME)));
    }
    return {};
}

// "21.0 × 29.7 cm"
static TempStr SizeCmTemp(float dxInch, float dyInch) {
    return fmt("%.1f \xc3\x97 %.1f cm", dxInch * 2.54f, dyInch * 2.54f);
}

static void PdUpdateLabels(SumatraPrintDlg* d) {
    int n = len(d->sheets);
    bool ok = d->settingsOk && n > 0;
    EnableWindow(d->btnPrint, ok);
    EnableWindow(d->btnPrev, ok && d->curr > 0);
    EnableWindow(d->btnNext, ok && d->curr < n - 1);
    EnableWindow(d->chkCollate, true);
    if (!ok) {
        HwndSetText(d->lblSheet, d->error ? d->error : Tr("Nothing to print"));
        HwndSetText(d->lblDoc, StrL(""));
        HwndSetText(d->lblPaper, StrL(""));
        return;
    }
    const PrintData& pd = *d->pd;
    EngineBase& engine = *pd.engine;
    int pageNo = d->sheets[d->curr];

    RectF docRect = len(pd.sel) > 0 ? BoundSelectionOnPage(pd.sel, pageNo) : engine.PageMediabox(pageNo);
    SizeF docIn = engine.Transform(docRect, pageNo, 1.0f / d->fileDPI, 0).Size();
    Str docWhat = len(pd.sel) > 0 ? Tr("Selection:") : Tr("Document:");
    HwndSetText(d->lblDoc, fmt("%s %s", docWhat, SizeCmTemp(docIn.dx, docIn.dy)));

    if (PdComputeLayout(d)) {
        const PrintGeometry& g = d->geom;
        SizeF paperIn((float)g.paperSize.dx / g.dpiX, (float)g.paperSize.dy / g.dpiY);
        // mixed page sizes go to a paper per page: then the driver's paper isn't the one
        TempStr name = pd.advData.perPagePaperSize ? TempStr{} : PrinterPaperNameTemp(pd.printer);
        if (len(name) == 0) {
            name = PaperFormatNameTemp(paperIn);
        }
        TempStr size = SizeCmTemp(paperIn.dx, paperIn.dy);
        TempStr paper = name ? fmt("%s %s, %s", Tr("Paper:"), name, size) : fmt("%s %s", Tr("Paper:"), size);
        HwndSetText(d->lblPaper, paper);

        float zoom = len(pd.sel) > 0 ? d->selZoom : d->layout.zoom;
        int pct = (int)lroundf(zoom / std::max(0.0001f, g.dpiFactor) * 100.f);
        TempStr sheet;
        if (len(pd.sel) > 0) {
            sheet = fmt(Tr("Sheet %d of %d (selection on page %d)").s, d->curr + 1, n, pageNo);
        } else {
            sheet = fmt(Tr("Sheet %d of %d (page %d)").s, d->curr + 1, n, pageNo);
        }
        HwndSetText(d->lblSheet, fmt("%s  \xc2\xb7  %s %d%%", sheet, Tr("Scale:"), pct));
    }
}

static PrintScaleChoice PdScaleChoice(SumatraPrintDlg* d) {
    if (IsChecked(d->rbFit)) {
        return PrintScaleChoice::Fit;
    }
    if (IsChecked(d->rbActual)) {
        return PrintScaleChoice::Actual;
    }
    if (IsChecked(d->rbStretch)) {
        return PrintScaleChoice::Stretch;
    }
    if (IsChecked(d->rbCustom)) {
        return PrintScaleChoice::Custom;
    }
    return PrintScaleChoice::Shrink;
}

static PrintRotationAdv PdOrientation(SumatraPrintDlg* d) {
    if (IsChecked(d->rbOrientPortrait)) {
        return PrintRotationAdv::Portrait;
    }
    if (IsChecked(d->rbOrientLandscape)) {
        return PrintRotationAdv::Landscape;
    }
    return PrintRotationAdv::Auto;
}

// copies, collate and orientation go to the printer in its DEVMODE, as the
// classic dialog does
static bool PdApplyToDevMode(SumatraPrintDlg* d, int copies, PrintRotationAdv orientation) {
    DEVMODEW* dm = d->pd->printer->devMode;
    if (!dm) {
        return false;
    }
    dm->dmCopies = (short)copies;
    dm->dmFields |= DM_COPIES;
    dm->dmCollate = IsChecked(d->chkCollate) ? DMCOLLATE_TRUE : DMCOLLATE_FALSE;
    dm->dmFields |= DM_COLLATE;
    short orient = d->baseOrientation;
    if (orientation == PrintRotationAdv::Portrait) {
        orient = DMORIENT_PORTRAIT;
    } else if (orientation == PrintRotationAdv::Landscape) {
        orient = DMORIENT_LANDSCAPE;
    }
    bool changed = !(dm->dmFields & DM_ORIENTATION) || dm->dmOrientation != orient;
    dm->dmOrientation = orient;
    dm->dmFields |= DM_ORIENTATION;
    return changed;
}

// reads the controls into the job, then lays out and shows the preview again
static void PdUpdate(SumatraPrintDlg* d) {
    PrintData& pd = *d->pd;
    d->settingsOk = true;
    d->error = {};

    int copies = 1;
    {
        TempStr s = HwndGetTextTemp(d->edCopies);
        copies = atoi(s.s ? s.s : "");
        if (copies < 1 || copies > 9999) {
            d->settingsOk = false;
            d->error = Tr("Enter a number of copies between 1 and 9999");
            copies = 1;
        }
    }

    Print_Advanced_Data adv = pd.advData;
    int subset = (int)SendMessageW(d->cbSubset, CB_GETCURSEL, 0, 0);
    adv.range = subset == 1 ? PrintRangeAdv::Odd : (subset == 2 ? PrintRangeAdv::Even : PrintRangeAdv::All);

    PrintScaleChoice choice = PdScaleChoice(d);
    adv.customScale = 0;
    adv.customOffsetX = 0;
    adv.customOffsetY = 0;
    switch (choice) {
        case PrintScaleChoice::Fit:
            adv.scale = PrintScaleAdv::Fit;
            break;
        case PrintScaleChoice::Shrink:
            adv.scale = PrintScaleAdv::Shrink;
            break;
        case PrintScaleChoice::Stretch:
            adv.scale = PrintScaleAdv::Stretch;
            break;
        case PrintScaleChoice::Actual:
            adv.scale = PrintScaleAdv::None;
            adv.customScale = 100.f;
            break;
        case PrintScaleChoice::Custom: {
            adv.scale = PrintScaleAdv::None;
            TempStr s = HwndGetTextTemp(d->edCustom);
            float pct = (float)atof(s.s ? s.s : "");
            if (!(pct >= kPdMinScale && pct <= kPdMaxScale)) {
                if (d->settingsOk) {
                    d->error = Tr("Enter a scale between 1% and 1000%");
                }
                d->settingsOk = false;
                pct = 100.f;
            }
            adv.customScale = pct;
            adv.customOffsetX = d->customOffsetX;
            adv.customOffsetY = d->customOffsetY;
        } break;
    }
    if (choice != PrintScaleChoice::Custom) {
        d->customOffsetX = 0;
        d->customOffsetY = 0;
    }
    PrintRotationAdv orientation = PdOrientation(d);
    adv.rotation = orientation;

    VecClear(pd.sel);
    VecClear(pd.ranges);
    if (IsChecked(d->rbSelection) && len(d->tabSel) > 0) {
        pd.sel = d->tabSel;
    } else if (IsChecked(d->rbCurrent)) {
        PRINTPAGERANGE pr = {(DWORD)d->currentPage, (DWORD)d->currentPage};
        VecAppend(pd.ranges, pr);
    } else if (IsChecked(d->rbPages)) {
        TempStr s = HwndGetTextTemp(d->edPages);
        if (!ParsePrintPageRanges(s, d->nPages, pd.ranges)) {
            if (d->settingsOk) {
                d->error = fmt(Tr("Enter pages like 1-3, 5 (the document has %d pages)").s, d->nPages);
            }
            d->settingsOk = false;
        }
    } else {
        PRINTPAGERANGE pr = {1, (DWORD)d->nPages};
        VecAppend(pd.ranges, pr);
    }

    bool orientationChanged = PdApplyToDevMode(d, copies, orientation);
    bool rotationChanged = adv.rotation != pd.advData.rotation;
    pd.advData = adv;
    if (orientationChanged || rotationChanged) {
        PdResetGeometry(d);
    }

    int nOld = len(d->sheets);
    VecClear(d->sheets);
    if (d->settingsOk) {
        CollectPrintedSheets(pd, d->sheets);
        if (len(d->sheets) == 0 && d->settingsOk) {
            d->error = Tr("Nothing to print");
        }
    }
    if (len(d->sheets) != nOld && pd.advData.perPagePaperSize) {
        PdResetGeometry(d);
    }
    d->curr = limitValue(d->curr, 0, std::max(0, len(d->sheets) - 1));

    int nCopies = copies;
    EnableWindow(d->chkCollate, nCopies > 1);
    PdInvalidatePreview(d);
    PdUpdateLabels(d);
}

static void PdGoTo(SumatraPrintDlg* d, int idx) {
    int n = len(d->sheets);
    if (n == 0) {
        return;
    }
    idx = limitValue(idx, 0, n - 1);
    if (idx == d->curr) {
        return;
    }
    d->curr = idx;
    PdInvalidatePreview(d);
    PdUpdateLabels(d);
}

static void PdSetPrinterControls(SumatraPrintDlg* d) {
    DEVMODEW* dm = d->pd->printer->devMode;
    d->baseOrientation = DMORIENT_PORTRAIT;
    if (dm && (dm->dmFields & DM_ORIENTATION)) {
        d->baseOrientation = dm->dmOrientation;
    }
}

// switches the job to the printer at index idx of the list
static bool PdSelectPrinter(SumatraPrintDlg* d, int idx) {
    if (idx < 0 || idx >= len(d->printerNames)) {
        return false;
    }
    Str name = d->printerNames[idx];
    Printer* printer = NewPrinter(name);
    if (!printer) {
        logf("SumatraPrintDlg: NewPrinter('%s') failed\n", name);
        PrintWarning(d->win, Tr("Couldn't initialize printer"), Tr("Printing problem."));
        return false;
    }
    // the settings picked for this printer earlier in this session
    if (gLastPrinterName && str::Eq(gLastPrinterName, name) && defaultDevMode) {
        DEVMODEW* p = defaultDevMode.Get();
        printer->SetDevMode((DEVMODEW*)MemDup(nullptr, p, (size_t)(p->dmSize + p->dmDriverExtra)));
    }
    delete d->pd->printer;
    d->pd->printer = printer;
    ValidatePrinterDevMode(printer);
    PdSetPrinterControls(d);
    int collatePref = CollateDefaultPref();
    DEVMODEW* dm = printer->devMode;
    bool collate = collatePref >= 0 ? collatePref == 1 : (dm && (dm->dmFields & DM_COLLATE) && dm->dmCollate);
    SetChecked(d->chkCollate, collate);
    PdResetGeometry(d);
    return true;
}

// the printer driver's own settings: paper, quality, duplex, ...
static void PdShowPrinterProperties(SumatraPrintDlg* d) {
    Printer* printer = d->pd->printer;
    if (!printer || !printer->devMode) {
        return;
    }
    WCHAR* nameW = CWStrTemp(printer->name);
    HANDLE hPrinter = nullptr;
    if (!OpenPrinterW(nameW, &hPrinter, nullptr) || !hPrinter) {
        PrintWarning(d->win, Tr("Couldn't initialize printer"), Tr("Printing problem."));
        return;
    }
    LONG size = DocumentPropertiesW(d->hwnd, hPrinter, nameW, nullptr, nullptr, 0);
    if (size > 0) {
        auto* out = (DEVMODEW*)calloc(1, (size_t)size);
        LONG res = DocumentPropertiesW(d->hwnd, hPrinter, nameW, out, printer->devMode,
                                       DM_IN_BUFFER | DM_OUT_BUFFER | DM_IN_PROMPT);
        if (res == IDOK) {
            PrintRotationAdv forced = PdOrientation(d);
            printer->SetDevMode(out);
            out = nullptr;
            PdSetPrinterControls(d);
            // an orientation picked in the driver wins over ours
            DEVMODEW* dm = printer->devMode;
            if (forced != PrintRotationAdv::Auto && (dm->dmFields & DM_ORIENTATION)) {
                short want = (short)(forced == PrintRotationAdv::Portrait ? DMORIENT_PORTRAIT : DMORIENT_LANDSCAPE);
                if (dm->dmOrientation != want) {
                    SetChecked(d->rbOrientPortrait, false);
                    SetChecked(d->rbOrientLandscape, false);
                    SetChecked(d->rbOrientAuto, true);
                }
            }
            if ((dm->dmFields & DM_COPIES) && dm->dmCopies >= 1) {
                d->ignoreEdits = true;
                HwndSetText(d->edCopies, fmt("%d", (int)dm->dmCopies));
                d->ignoreEdits = false;
            }
            if (dm->dmFields & DM_COLLATE) {
                SetChecked(d->chkCollate, dm->dmCollate == DMCOLLATE_TRUE);
            }
            PdResetGeometry(d);
            PdUpdate(d);
        }
        free(out);
    }
    ClosePrinter(hPrinter);
}

static void PdSetScaleChoice(SumatraPrintDlg* d, PrintScaleChoice c) {
    HWND rbs[] = {d->rbFit, d->rbActual, d->rbShrink, d->rbStretch, d->rbCustom};
    for (int i = 0; i < (int)dimof(rbs); i++) {
        SetChecked(rbs[i], i == (int)c);
    }
}

// the frame was dragged or resized: turn it into Custom scale and offset
static void PdApplyFrame(SumatraPrintDlg* d, RectF frame) {
    const PrintGeometry& g = d->geom;
    float kNew = frame.dx / std::max(1.f, d->devPrintable.dx);
    // the page stays where it is on screen: its scale on screen is kept
    float zoomOld = d->layout.zoom;
    if (d->layout.isStretch) {
        // stretching scales the two axes differently: start from the larger
        RectF mb = d->pd->engine->PageMediabox(d->sheets[d->curr]);
        SizeF sz = d->pd->engine->Transform(mb, d->sheets[d->curr], 1.f, d->layout.rotation).Size();
        zoomOld = std::max(d->devPage.dx / std::max(1.f, sz.dx), d->devPage.dy / std::max(1.f, sz.dy));
    }
    float zoomNew = zoomOld * d->viewK / kNew;
    float pct = zoomNew / std::max(0.0001f, g.dpiFactor) * 100.f;
    pct = limitValue(pct, kPdMinScale, kPdMaxScale);
    pct = roundf(pct * 10.f) / 10.f;
    zoomNew = g.dpiFactor * pct / 100.f;

    // where the page's top-left lands, relative to the frame's top-left, in device pixels
    RectF pageOnScreen = PdToScreen(d, d->devPage);
    float ox = (pageOnScreen.x - frame.x) / kNew;
    float oy = (pageOnScreen.y - frame.y) / kNew;

    // the page centered at that scale, to measure the offset from
    Print_Advanced_Data adv = d->pd->advData;
    adv.scale = PrintScaleAdv::None;
    adv.customScale = pct;
    adv.customOffsetX = 0;
    adv.customOffsetY = 0;
    int pageNo = d->sheets[d->curr];
    PrintPageLayout centered = CalculatePrintPageLayout(*d->pd->engine, pageNo, adv, g.paperSize, g.printable, g.dpiX,
                                                        g.dpiY, g.portrait, d->pd->printer->name);
    d->customOffsetX = (ox - (float)centered.offset.x) / g.dpiX;
    d->customOffsetY = (oy - (float)centered.offset.y) / g.dpiY;

    PdSetScaleChoice(d, PrintScaleChoice::Custom);
    d->ignoreEdits = true;
    if (pct == roundf(pct)) {
        HwndSetText(d->edCustom, fmt("%d", (int)pct));
    } else {
        HwndSetText(d->edCustom, fmt("%.1f", pct));
    }
    d->ignoreEdits = false;
    PdUpdate(d);
}

static FrameDrag PdHitTest(SumatraPrintDlg* d, Point pt) {
    if (!PdCanDragFrame(d)) {
        return FrameDrag::None;
    }
    RECT rc = PdRoundRect(PdFrameOnScreen(d));
    int h = PdS(d, kPdHandle) + PdS(d, 3);
    auto isNear = [&](int x, int y) { return abs(pt.x - x) <= h && abs(pt.y - y) <= h; };
    if (isNear(rc.left, rc.top)) {
        return FrameDrag::ResizeTL;
    }
    if (isNear(rc.right, rc.top)) {
        return FrameDrag::ResizeTR;
    }
    if (isNear(rc.left, rc.bottom)) {
        return FrameDrag::ResizeBL;
    }
    if (isNear(rc.right, rc.bottom)) {
        return FrameDrag::ResizeBR;
    }
    if (pt.x > rc.left && pt.x < rc.right && pt.y > rc.top && pt.y < rc.bottom) {
        return FrameDrag::Move;
    }
    return FrameDrag::None;
}

static LPCWSTR PdCursorFor(FrameDrag h) {
    switch (h) {
        case FrameDrag::Move:
            return IDC_SIZEALL;
        case FrameDrag::ResizeTL:
        case FrameDrag::ResizeBR:
            return IDC_SIZENWSE;
        case FrameDrag::ResizeTR:
        case FrameDrag::ResizeBL:
            return IDC_SIZENESW;
        default:
            return IDC_ARROW;
    }
}

static void PdDragTo(SumatraPrintDlg* d, Point pt) {
    RectF f0 = d->dragFrame0;
    float mx = (float)(pt.x - d->dragStart.x);
    float my = (float)(pt.y - d->dragStart.y);
    if (d->drag == FrameDrag::Move) {
        d->dragFrame = RectF(f0.x + mx, f0.y + my, f0.dx, f0.dy);
    } else {
        // the opposite corner stays put; the paper's proportions are kept
        float aspect = f0.dx / std::max(1.f, f0.dy);
        bool left = d->drag == FrameDrag::ResizeTL || d->drag == FrameDrag::ResizeBL;
        bool top = d->drag == FrameDrag::ResizeTL || d->drag == FrameDrag::ResizeTR;
        float ax = left ? f0.x + f0.dx : f0.x;
        float ay = top ? f0.y + f0.dy : f0.y;
        float w = left ? ax - (float)pt.x : (float)pt.x - ax;
        float h = top ? ay - (float)pt.y : (float)pt.y - ay;
        w = std::max(w, h * aspect);
        float minW = (float)PdS(d, 24);
        w = std::max(w, minW);
        h = w / aspect;
        d->dragFrame = RectF(left ? ax - w : ax, top ? ay - h : ay, w, h);
    }
    RECT rc = {d->panel.x, d->panel.y, d->panel.x + d->panel.dx, d->panel.y + d->panel.dy};
    InvalidateRect(d->hwnd, &rc, FALSE);
}

static HWND PdCreate(SumatraPrintDlg* d, const WCHAR* cls, Str text, DWORD style, int id, DWORD exStyle = 0) {
    HWND h = CreateWindowExW(exStyle, cls, CWStrTemp(text), WS_CHILD | WS_VISIBLE | style, 0, 0, 0, 0, d->hwnd,
                             (HMENU)(INT_PTR)id, GetInstance(), nullptr);
    return h;
}

static HWND PdButton(SumatraPrintDlg* d, Str text, int id, DWORD extra = 0) {
    return PdCreate(d, L"BUTTON", text, WS_TABSTOP | WS_GROUP | BS_PUSHBUTTON | extra, id);
}

static HWND PdRadio(SumatraPrintDlg* d, Str text, int id, bool first) {
    DWORD style = BS_AUTORADIOBUTTON | (first ? WS_GROUP | WS_TABSTOP : 0);
    return PdCreate(d, L"BUTTON", text, style, id);
}

static HWND PdLabel(SumatraPrintDlg* d, Str text, DWORD extra = 0) {
    return PdCreate(d, L"STATIC", text, SS_LEFT | extra, kPdStatic);
}

static HWND PdGroup(SumatraPrintDlg* d, Str text) {
    return PdCreate(d, L"BUTTON", text, BS_GROUPBOX, kPdStatic);
}

static HFONT PdCreateFont(int dpi) {
    NONCLIENTMETRICSW ncm{};
    ncm.cbSize = sizeof(ncm);
    LOGFONTW lf{};
    if (SystemParametersInfoW(SPI_GETNONCLIENTMETRICS, sizeof(ncm), &ncm, 0)) {
        lf = ncm.lfMessageFont;
    } else {
        lstrcpynW(lf.lfFaceName, L"Segoe UI", LF_FACESIZE);
    }
    // the system metrics are at the system DPI; the dialog may be on another monitor
    lf.lfHeight = -MulDiv(9, dpi, 72);
    lf.lfWidth = 0;
    return CreateFontIndirectW(&lf);
}

static void PdLayout(SumatraPrintDlg* d) {
    RECT rc;
    GetClientRect(d->hwnd, &rc);
    int cdx = (int)(rc.right - rc.left);
    int cdy = (int)(rc.bottom - rc.top);
    auto S = [&](int n) { return PdS(d, n); };
    auto mv = [&](HWND h, int x, int y, int dx, int dy) { MoveWindow(h, x, y, dx, dy, FALSE); };

    int m = S(12);
    int leftW = S(400);
    int x0 = m;
    int y = m;
    int rowDy = S(24);
    int btnDy = S(26);

    // printer
    mv(d->lblPrinter, x0, y + S(4), S(64), S(18));
    mv(d->cbPrinter, x0 + S(66), y, leftW - S(66) - S(104), S(300));
    mv(d->btnProps, x0 + leftW - S(98), y - S(1), S(98), btnDy);
    y += S(34);
    // copies
    mv(d->lblCopies, x0, y + S(4), S(64), S(18));
    mv(d->edCopies, x0 + S(66), y, S(64), S(22));
    mv(d->spinCopies, x0 + S(66) + S(64), y, S(18), S(22));
    mv(d->chkCollate, x0 + S(166), y + S(2), S(160), S(20));
    y += S(36);

    // pages
    int gy = y;
    int gx = x0 + S(10);
    y += S(20);
    mv(d->rbAll, gx, y, S(180), S(20));
    mv(d->rbCurrent, gx + S(190), y, S(190), S(20));
    y += rowDy;
    mv(d->rbSelection, gx, y, S(180), S(20));
    y += rowDy;
    mv(d->rbPages, gx, y + S(1), S(80), S(20));
    mv(d->edPages, gx + S(84), y, leftW - S(10) - S(84) - S(12), S(22));
    y += rowDy + S(4);
    mv(d->lblSubset, gx, y + S(3), S(80), S(18));
    mv(d->cbSubset, gx + S(84), y, S(200), S(200));
    y += S(32);
    mv(d->grpPages, x0, gy, leftW, y - gy);
    y += S(8);

    // page sizing
    gy = y;
    y += S(20);
    mv(d->rbFit, gx, y, S(180), S(20));
    mv(d->rbActual, gx + S(190), y, S(190), S(20));
    y += rowDy;
    mv(d->rbShrink, gx, y, S(180), S(20));
    mv(d->rbStretch, gx + S(190), y, S(190), S(20));
    y += rowDy;
    mv(d->rbCustom, gx, y + S(1), S(140), S(20));
    mv(d->edCustom, gx + S(144), y, S(64), S(22));
    mv(d->lblPercent, gx + S(212), y + S(3), S(20), S(18));
    y += S(30);
    mv(d->lblHint, gx, y, leftW - S(20), S(34));
    y += S(40);
    mv(d->grpScale, x0, gy, leftW, y - gy);
    y += S(8);

    // orientation
    gy = y;
    y += S(20);
    mv(d->rbOrientAuto, gx, y, S(120), S(20));
    mv(d->rbOrientPortrait, gx + S(124), y, S(120), S(20));
    mv(d->rbOrientLandscape, gx + S(248), y, S(130), S(20));
    y += S(30);
    mv(d->grpOrient, x0, gy, leftW, y - gy);

    // bottom row
    int by = cdy - m - btnDy;
    mv(d->btnSystem, x0, by, S(150), btnDy);
    mv(d->btnCancel, cdx - m - S(96), by, S(96), btnDy);
    mv(d->btnPrint, cdx - m - S(96) - S(8) - S(96), by, S(96), btnDy);

    // the preview, right of the settings
    int rx = x0 + leftW + S(16);
    int rdx = std::max(S(100), cdx - rx - m);
    mv(d->lblDoc, rx, m, rdx, S(18));
    mv(d->lblPaper, rx, m + S(20), rdx, S(18));
    int navY = by - S(12) - btnDy;
    int py = m + S(44);
    d->panel = Rect(rx, py, rdx, std::max(S(60), navY - S(8) - py));
    int navW = S(32);
    mv(d->btnPrev, rx, navY, navW, btnDy);
    mv(d->btnNext, rx + rdx - navW, navY, navW, btnDy);
    mv(d->lblSheet, rx + navW + S(6), navY + S(5), std::max(0, rdx - 2 * navW - S(12)), S(18));

    PdInvalidatePreview(d);
    InvalidateRect(d->hwnd, nullptr, TRUE);
}

static void PdSetDpi(SumatraPrintDlg* d, int dpi) {
    d->dpi = dpi > 0 ? dpi : 96;
    HFONT newFont = PdCreateFont(d->dpi);
    for (HWND h = GetWindow(d->hwnd, GW_CHILD); h; h = GetWindow(h, GW_HWNDNEXT)) {
        SendMessageW(h, WM_SETFONT, (WPARAM)newFont, FALSE);
    }
    if (d->font) {
        DeleteObject(d->font);
    }
    d->font = newFont;
}

static void PdOnCreate(SumatraPrintDlg* d) {
    // creation order is the Tab order
    d->lblPrinter = PdLabel(d, Tr("P&rinter:"));
    d->cbPrinter =
        PdCreate(d, L"COMBOBOX", StrL(""), WS_TABSTOP | WS_GROUP | WS_VSCROLL | CBS_DROPDOWNLIST, kPdPrinter);
    d->btnProps = PdButton(d, Tr("Pr&operties"), kPdProperties);
    d->lblCopies = PdLabel(d, Tr("&Copies:"));
    d->edCopies = PdCreate(d, L"EDIT", StrL("1"), WS_TABSTOP | WS_GROUP | ES_NUMBER | ES_AUTOHSCROLL, kPdCopies,
                           WS_EX_CLIENTEDGE);
    d->spinCopies = PdCreate(d, L"msctls_updown32", StrL(""),
                             UDS_SETBUDDYINT | UDS_ALIGNRIGHT | UDS_ARROWKEYS | UDS_NOTHOUSANDS, kPdCopiesSpin);
    SendMessageW(d->spinCopies, UDM_SETBUDDY, (WPARAM)d->edCopies, 0);
    SendMessageW(d->spinCopies, UDM_SETRANGE32, 1, 9999);
    d->chkCollate = PdCreate(d, L"BUTTON", Tr("Co&llate"), WS_TABSTOP | WS_GROUP | BS_AUTOCHECKBOX, kPdCollate);

    d->grpPages = PdGroup(d, Tr("Pages to print"));
    d->rbAll = PdRadio(d, Tr("&All"), kPdAll, true);
    d->rbCurrent = PdRadio(d, Tr("C&urrent page"), kPdCurrent, false);
    d->rbSelection = PdRadio(d, Tr("Selectio&n"), kPdSelection, false);
    d->rbPages = PdRadio(d, Tr("Pa&ges:"), kPdPages, false);
    d->edPages = PdCreate(d, L"EDIT", StrL(""), WS_TABSTOP | WS_GROUP | ES_AUTOHSCROLL, kPdPagesEdit, WS_EX_CLIENTEDGE);
    d->lblSubset = PdLabel(d, Tr("Pri&nt:"));
    d->cbSubset = PdCreate(d, L"COMBOBOX", StrL(""), WS_TABSTOP | WS_GROUP | WS_VSCROLL | CBS_DROPDOWNLIST, kPdSubset);
    CbAddString(d->cbSubset, Tr("All pages in range"));
    CbAddString(d->cbSubset, Tr("&Odd pages only"));
    CbAddString(d->cbSubset, Tr("&Even pages only"));
    SendMessageW(d->cbSubset, CB_SETCURSEL, 0, 0);

    d->grpScale = PdGroup(d, Tr("Page sizing"));
    d->rbFit = PdRadio(d, Tr("&Fit"), kPdFit, true);
    d->rbActual = PdRadio(d, Tr("Ac&tual size"), kPdActual, false);
    d->rbShrink = PdRadio(d, Tr("&Shrink oversized pages"), kPdShrink, false);
    d->rbStretch = PdRadio(d, Tr("Stret&ch to fill paper"), kPdStretch, false);
    d->rbCustom = PdRadio(d, Tr("Custo&m scale:"), kPdCustom, false);
    d->edCustom =
        PdCreate(d, L"EDIT", StrL("100"), WS_TABSTOP | WS_GROUP | ES_AUTOHSCROLL, kPdCustomEdit, WS_EX_CLIENTEDGE);
    d->lblPercent = PdLabel(d, StrL("%"));
    d->lblHint = PdLabel(d, Tr("In the preview, drag the blue frame to move what gets printed, or drag its "
                               "corners to scale it."));

    d->grpOrient = PdGroup(d, Tr("Orientation"));
    d->rbOrientAuto = PdRadio(d, Tr("A&utomatic"), kPdOrientAuto, true);
    d->rbOrientPortrait = PdRadio(d, Tr("Portra&it"), kPdOrientPortrait, false);
    d->rbOrientLandscape = PdRadio(d, Tr("Lan&dscape"), kPdOrientLandscape, false);

    d->lblDoc = PdLabel(d, StrL(""), SS_NOPREFIX);
    d->lblPaper = PdLabel(d, StrL(""), SS_NOPREFIX);
    d->btnPrev = PdButton(d, StrL("<"), kPdPrev);
    d->lblSheet = PdLabel(d, StrL(""), SS_CENTER | SS_NOPREFIX);
    d->btnNext = PdButton(d, StrL(">"), kPdNext);

    d->btnSystem = PdButton(d, Tr("S&ystem Dialog..."), kPdSystem);
    d->btnPrint = PdButton(d, Tr("&Print"), kPdPrint, BS_DEFPUSHBUTTON);
    d->btnCancel = PdButton(d, Tr("Cancel"), kPdCancel);

    PdSetDpi(d, DpiGetForHwnd(d->hwnd));
}

static LRESULT CALLBACK PrintDlgWndProc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    if (msg == WM_NCCREATE) {
        auto* cs = (CREATESTRUCTW*)lp;
        auto* d = (SumatraPrintDlg*)cs->lpCreateParams;
        d->hwnd = hwnd;
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, (LONG_PTR)d);
        return DefWindowProcW(hwnd, msg, wp, lp);
    }
    auto* d = (SumatraPrintDlg*)GetWindowLongPtrW(hwnd, GWLP_USERDATA);
    if (!d) {
        return DefWindowProcW(hwnd, msg, wp, lp);
    }

    switch (msg) {
        case WM_CREATE:
            PdOnCreate(d);
            return 0;

        case WM_SIZE:
            PdLayout(d);
            return 0;

        case WM_GETMINMAXINFO: {
            auto* mmi = (MINMAXINFO*)lp;
            mmi->ptMinTrackSize.x = PdS(d, 760);
            mmi->ptMinTrackSize.y = PdS(d, 560);
            return 0;
        }

        case WM_DPICHANGED: {
            PdSetDpi(d, HIWORD(wp));
            auto* rc = (RECT*)lp;
            SetWindowPos(hwnd, nullptr, rc->left, rc->top, rc->right - rc->left, rc->bottom - rc->top,
                         SWP_NOZORDER | SWP_NOACTIVATE);
            PdLayout(d);
            return 0;
        }

        case WM_ERASEBKGND: {
            HDC hdc = (HDC)wp;
            RECT rc;
            GetClientRect(hwnd, &rc);
            // the preview paints itself
            ExcludeClipRect(hdc, d->panel.x, d->panel.y, d->panel.x + d->panel.dx, d->panel.y + d->panel.dy);
            FillRect(hdc, &rc, GetSysColorBrush(COLOR_BTNFACE));
            return 1;
        }

        case WM_PAINT: {
            PAINTSTRUCT ps;
            HDC hdc = BeginPaint(hwnd, &ps);
            PdPaintPreview(d, hdc);
            EndPaint(hwnd, &ps);
            return 0;
        }

        case WM_CTLCOLORSTATIC: {
            HDC hdc = (HDC)wp;
            SetBkColor(hdc, GetSysColor(COLOR_BTNFACE));
            SetTextColor(hdc, GetSysColor(COLOR_BTNTEXT));
            if ((HWND)lp == d->lblSheet && !d->settingsOk) {
                SetTextColor(hdc, RGB(0xc0, 0x00, 0x00));
            }
            return (LRESULT)GetSysColorBrush(COLOR_BTNFACE);
        }

        case WM_TIMER:
            if (wp == kPdTimerUpdate) {
                KillTimer(hwnd, kPdTimerUpdate);
                PdUpdate(d);
                return 0;
            }
            break;

        case WM_SETCURSOR:
            if ((HWND)wp == hwnd && LOWORD(lp) == HTCLIENT) {
                POINT pt;
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                FrameDrag h = d->drag != FrameDrag::None ? d->drag : PdHitTest(d, Point(pt.x, pt.y));
                SetCursor(LoadCursorW(nullptr, PdCursorFor(h)));
                return TRUE;
            }
            break;

        case WM_LBUTTONDOWN: {
            Point pt(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            FrameDrag h = PdHitTest(d, pt);
            if (h != FrameDrag::None) {
                d->drag = h;
                d->dragStart = pt;
                d->dragFrame0 = PdToScreen(d, d->devPrintable);
                d->dragFrame = d->dragFrame0;
                SetCapture(hwnd);
            }
            return 0;
        }

        case WM_MOUSEMOVE:
            if (d->drag != FrameDrag::None) {
                PdDragTo(d, Point(GET_X_LPARAM(lp), GET_Y_LPARAM(lp)));
            }
            return 0;

        case WM_LBUTTONUP:
            if (d->drag != FrameDrag::None) {
                PdDragTo(d, Point(GET_X_LPARAM(lp), GET_Y_LPARAM(lp)));
                RectF frame = d->dragFrame;
                RectF frame0 = d->dragFrame0;
                bool moved = fabsf(frame.x - frame0.x) >= 1 || fabsf(frame.y - frame0.y) >= 1 ||
                             fabsf(frame.dx - frame0.dx) >= 1;
                ReleaseCapture(); // ends the drag in WM_CAPTURECHANGED
                if (moved) {
                    PdApplyFrame(d, frame);
                }
            }
            return 0;

        case WM_CAPTURECHANGED:
            if (d->drag != FrameDrag::None) {
                d->drag = FrameDrag::None;
                RECT rc = {d->panel.x, d->panel.y, d->panel.x + d->panel.dx, d->panel.y + d->panel.dy};
                InvalidateRect(hwnd, &rc, FALSE);
            }
            return 0;

        case WM_LBUTTONDBLCLK: {
            Point pt(GET_X_LPARAM(lp), GET_Y_LPARAM(lp));
            if (PdHitTest(d, pt) != FrameDrag::None) {
                PdSetScaleChoice(d, PrintScaleChoice::Fit);
                PdUpdate(d);
            }
            return 0;
        }

        case WM_COMMAND: {
            int id = LOWORD(wp);
            int code = HIWORD(wp);
            switch (id) {
                case kPdPrint:
                    if (d->settingsOk && len(d->sheets) > 0) {
                        d->result = PrintDlgResult::Print;
                        d->done = true;
                    }
                    return 0;
                case kPdCancel:
                    d->result = PrintDlgResult::Cancel;
                    d->done = true;
                    return 0;
                case kPdSystem:
                    d->result = PrintDlgResult::SystemDialog;
                    d->done = true;
                    return 0;
                case kPdProperties:
                    PdShowPrinterProperties(d);
                    return 0;
                case kPdPrev:
                    PdGoTo(d, d->curr - 1);
                    return 0;
                case kPdNext:
                    PdGoTo(d, d->curr + 1);
                    return 0;
                case kPdPrinter:
                    if (code == CBN_SELCHANGE) {
                        int idx = (int)SendMessageW(d->cbPrinter, CB_GETCURSEL, 0, 0);
                        PdSelectPrinter(d, idx);
                        PdUpdate(d);
                    }
                    return 0;
                case kPdSubset:
                    if (code == CBN_SELCHANGE) {
                        PdUpdate(d);
                    }
                    return 0;
                case kPdCopies:
                case kPdPagesEdit:
                case kPdCustomEdit:
                    if (code == EN_CHANGE && !d->ignoreEdits) {
                        if (id == kPdCustomEdit && !IsChecked(d->rbCustom)) {
                            PdSetScaleChoice(d, PrintScaleChoice::Custom);
                        }
                        if (id == kPdPagesEdit && !IsChecked(d->rbPages)) {
                            SetChecked(d->rbAll, false);
                            SetChecked(d->rbCurrent, false);
                            SetChecked(d->rbSelection, false);
                            SetChecked(d->rbPages, true);
                        }
                        SetTimer(hwnd, kPdTimerUpdate, kPdUpdateDelayMs, nullptr);
                    }
                    return 0;
                case kPdCustom:
                    if (code == BN_CLICKED) {
                        // a typed scale starts centered
                        d->customOffsetX = 0;
                        d->customOffsetY = 0;
                        PdUpdate(d);
                    }
                    return 0;
                case kPdCollate:
                case kPdAll:
                case kPdCurrent:
                case kPdSelection:
                case kPdPages:
                case kPdFit:
                case kPdActual:
                case kPdShrink:
                case kPdStretch:
                case kPdOrientAuto:
                case kPdOrientPortrait:
                case kPdOrientLandscape:
                    if (code == BN_CLICKED) {
                        PdUpdate(d);
                    }
                    return 0;
            }
        } break;

        case WM_CLOSE:
            d->result = PrintDlgResult::Cancel;
            d->done = true;
            return 0;

        case WM_DESTROY:
            // also when the owner (the main window) goes away under us
            d->done = true;
            d->hwnd = nullptr;
            SetWindowLongPtrW(hwnd, GWLP_USERDATA, 0);
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wp, lp);
}

// the mouse wheel over the preview, PgUp / PgDn anywhere page through the sheets
static bool PdPreTranslate(SumatraPrintDlg* d, MSG& msg) {
    if (!d->hwnd || (msg.hwnd != d->hwnd && !IsChild(d->hwnd, msg.hwnd))) {
        return false;
    }
    if (msg.message == WM_MOUSEWHEEL) {
        POINT pt = {GET_X_LPARAM(msg.lParam), GET_Y_LPARAM(msg.lParam)};
        ScreenToClient(d->hwnd, &pt);
        bool overPanel = pt.x >= d->panel.x && pt.x < d->panel.x + d->panel.dx && pt.y >= d->panel.y &&
                         pt.y < d->panel.y + d->panel.dy;
        if (!overPanel) {
            return false;
        }
        d->wheelDelta += GET_WHEEL_DELTA_WPARAM(msg.wParam);
        while (d->wheelDelta >= WHEEL_DELTA) {
            d->wheelDelta -= WHEEL_DELTA;
            PdGoTo(d, d->curr - 1);
        }
        while (d->wheelDelta <= -WHEEL_DELTA) {
            d->wheelDelta += WHEEL_DELTA;
            PdGoTo(d, d->curr + 1);
        }
        return true;
    }
    if (msg.message == WM_KEYDOWN) {
        if (msg.wParam == VK_PRIOR) {
            PdGoTo(d, d->curr - 1);
            return true;
        }
        if (msg.wParam == VK_NEXT) {
            PdGoTo(d, d->curr + 1);
            return true;
        }
    }
    return false;
}

static bool RegisterPrintDlgClass() {
    static bool registered = false;
    if (registered) {
        return true;
    }
    WNDCLASSEXW wcex{};
    wcex.cbSize = sizeof(wcex);
    wcex.style = CS_DBLCLKS;
    wcex.lpfnWndProc = PrintDlgWndProc;
    wcex.hInstance = GetInstance();
    wcex.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wcex.hIcon = LoadIconW(GetInstance(), MAKEINTRESOURCEW(IDI_SUMATRAPDF));
    wcex.lpszClassName = kPrintDlgClassName;
    registered = RegisterClassExW(&wcex) != 0 || GetLastError() == ERROR_CLASS_ALREADY_EXISTS;
    return registered;
}

static void EnumPrinterNames(StrVec& names) {
    DWORD flags = PRINTER_ENUM_LOCAL | PRINTER_ENUM_CONNECTIONS;
    DWORD needed = 0;
    DWORD count = 0;
    EnumPrintersW(flags, nullptr, 4, nullptr, 0, &needed, &count);
    if (needed == 0) {
        return;
    }
    auto* buf = (BYTE*)calloc(1, needed);
    if (EnumPrintersW(flags, nullptr, 4, buf, needed, &needed, &count)) {
        auto* infos = (PRINTER_INFO_4W*)buf;
        for (DWORD i = 0; i < count; i++) {
            if (infos[i].pPrinterName) {
                names.Append(ToUtf8Temp(infos[i].pPrinterName));
            }
        }
    }
    free(buf);
}

// Shows SumatraPDF's print dialog for the current document and prints from it.
// Returns SystemDialog when the user wants the classic one instead.
static PrintDlgResult RunSumatraPrintDialog(MainWindow* win, bool selectionByDefault, bool waitForCompletion) {
    DisplayModel* dm = win->AsFixed();
    if (!dm || !dm->GetEngine()) {
        return PrintDlgResult::SystemDialog;
    }
    if (!RegisterPrintDlgClass()) {
        logf("RunSumatraPrintDialog: RegisterClassExW failed, err=%u\n", GetLastError());
        return PrintDlgResult::SystemDialog;
    }
    EngineBase* engine = dm->GetEngine();
    EnsureFullLayout(dm);
    int nPages = dm->PageCount();
    if (nPages < 1) {
        return PrintDlgResult::Cancel;
    }

    auto* d = new SumatraPrintDlg();
    d->win = win;
    d->hwndOwner = MainWindowHwnd(win);
    d->nPages = nPages;
    d->currentPage = limitValue(dm->CurrentPageNo(), 1, nPages);
    WindowTab* tab = win->CurrentTab();
    if (tab && tab->selectionOnPage && len(*tab->selectionOnPage) > 0) {
        d->hasSelection = true;
        d->tabSel = *tab->selectionOnPage;
    }

    EnumPrinterNames(d->printerNames);
    if (len(d->printerNames) == 0) {
        delete d;
        PrintWarning(win, Tr("No printers are installed."), Tr("Printing problem."));
        return PrintDlgResult::Cancel;
    }
    int printerIdx = -1;
    TempStr defName = GetDefaultPrinterNameTemp();
    // the printer used last: in this session, else the one remembered in the settings
    Str lastName = gLastPrinterName ? gLastPrinterName : gSettings->printerDefaults.printer;
    for (int i = 0; i < len(d->printerNames); i++) {
        if (lastName && str::Eq(d->printerNames[i], lastName)) {
            printerIdx = i;
        }
    }
    for (int i = 0; printerIdx < 0 && i < len(d->printerNames); i++) {
        if (defName && str::Eq(d->printerNames[i], defName)) {
            printerIdx = i;
        }
    }
    if (printerIdx < 0) {
        printerIdx = 0;
    }

    // the job: its own engine (a clone, so the preview and the print thread
    // don't share the one the window renders with), the first printer for now
    Vec<PRINTPAGERANGE> ranges;
    PRINTPAGERANGE all = {1, (DWORD)nPages};
    VecAppend(ranges, all);
    Print_Advanced_Data advanced(PrintRangeAdv::All, defaultScaleAdv);
    SetPrintAdvancedDefaults(&advanced);
    Printer* placeholder = new Printer();
    placeholder->name = str::Dup(d->printerNames[printerIdx]);
    d->pd = new PrintData(engine, placeholder, ranges, advanced, dm->GetRotation());
    d->pd->mirror = dm->GetMirror();
    d->fileDPI = PrintFileDPI(*d->pd->engine, advanced);
    EnsureFullLayout(d->pd->engine);

    // most of the owner's monitor, centered on it
    HMONITOR hmon = MonitorFromWindow(d->hwndOwner, MONITOR_DEFAULTTONEAREST);
    MONITORINFO mi{};
    mi.cbSize = sizeof(mi);
    GetMonitorInfoW(hmon, &mi);
    RECT work = mi.rcWork;
    int workDx = (int)(work.right - work.left);
    int workDy = (int)(work.bottom - work.top);
    int monDpi = DpiGetForHwnd(d->hwndOwner);
    int dx = std::min(workDx, DpiScaleByDpi(monDpi, 1000));
    int dy = std::min(workDy, DpiScaleByDpi(monDpi, 700));
    int x = (int)work.left + (workDx - dx) / 2;
    int y = (int)work.top + (workDy - dy) / 2;

    TempStr fileName = path::GetBaseNameTemp(engine->FilePath());
    TempStr title = fmt("%s - %s", Tr("Print"), fileName);
    // no WS_EX_LAYOUTRTL even for RTL languages: it would mirror the page
    HWND hwnd = CreateWindowExW(WS_EX_DLGMODALFRAME | WS_EX_CONTROLPARENT, kPrintDlgClassName, CWStrTemp(title),
                                WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU | WS_THICKFRAME | WS_MAXIMIZEBOX, x, y, dx, dy,
                                d->hwndOwner, nullptr, GetInstance(), d);
    if (!hwnd) {
        logf("RunSumatraPrintDialog: CreateWindowExW failed, err=%u\n", GetLastError());
        delete d;
        return PrintDlgResult::SystemDialog;
    }

    // fill in the controls
    for (int i = 0; i < len(d->printerNames); i++) {
        CbAddString(d->cbPrinter, d->printerNames[i]);
    }
    SendMessageW(d->cbPrinter, CB_SETCURSEL, printerIdx, 0);
    if (!PdSelectPrinter(d, printerIdx)) {
        DestroyWindow(hwnd);
        delete d;
        return PrintDlgResult::SystemDialog;
    }
    EnableWindow(d->rbSelection, d->hasSelection);
    bool useSelection = d->hasSelection && selectionByDefault;
    SetChecked(useSelection ? d->rbSelection : d->rbAll, true);

    PrintScaleChoice scale = PrintScaleChoice::Shrink;
    if (gPdHasLast) {
        scale = gPdLastScale;
    } else if (defaultScaleAdv == PrintScaleAdv::Fit) {
        scale = PrintScaleChoice::Fit;
    } else if (defaultScaleAdv == PrintScaleAdv::Stretch) {
        scale = PrintScaleChoice::Stretch;
    } else if (defaultScaleAdv == PrintScaleAdv::None) {
        scale = PrintScaleChoice::Actual;
    }
    PdSetScaleChoice(d, scale);
    d->ignoreEdits = true;
    HwndSetText(d->edCustom, fmt("%d", (int)lroundf(gPdLastCustomScale)));
    d->ignoreEdits = false;
    if (scale == PrintScaleChoice::Custom) {
        d->customOffsetX = gPdLastOffsetX;
        d->customOffsetY = gPdLastOffsetY;
    }
    PrintRotationAdv orient = gPdHasLast ? gPdLastOrientation : PrintRotationAdv::Auto;
    SetChecked(d->rbOrientAuto, orient == PrintRotationAdv::Auto);
    SetChecked(d->rbOrientPortrait, orient == PrintRotationAdv::Portrait);
    SetChecked(d->rbOrientLandscape, orient == PrintRotationAdv::Landscape);

    PdLayout(d);
    PdUpdate(d);

    // modal: the main window takes no input while the dialog is up
    EnableWindow(d->hwndOwner, FALSE);
    ShowWindow(hwnd, SW_SHOW);
    SetFocus(d->btnPrint);

    bool quit = false;
    WPARAM quitCode = 0;
    MSG msg;
    while (!d->done) {
        BOOL ret = GetMessageW(&msg, nullptr, 0, 0);
        if (ret == 0 || ret == -1) {
            quit = ret == 0;
            quitCode = msg.wParam;
            break;
        }
        if (PdPreTranslate(d, msg)) {
            continue;
        }
        // Tab, arrows in radio groups, Enter (Print), Esc (Cancel), access keys
        if (d->hwnd && IsDialogMessageW(d->hwnd, &msg)) {
            continue;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // re-enable the owner first, or Windows activates some other app's window
    EnableWindow(d->hwndOwner, TRUE);
    if (d->hwnd) {
        SetActiveWindow(d->hwndOwner);
        DestroyWindow(d->hwnd);
    }
    if (quit) {
        // the main message loop must see WM_QUIT too
        PostQuitMessage((int)quitCode);
        delete d;
        return PrintDlgResult::Cancel;
    }

    PrintDlgResult result = d->result;
    logf("RunSumatraPrintDialog: result=%d sheets=%d\n", (int)result, len(d->sheets));
    if (result == PrintDlgResult::Print) {
        // remember the choices for the next time in this session
        PrintData* pd = d->pd;
        DEVMODEW* dmp = pd->printer->devMode;
        if (dmp) {
            DEVMODEW* copy = (DEVMODEW*)MemDup(nullptr, dmp, (size_t)(dmp->dmSize + dmp->dmDriverExtra));
            // the next job starts from one copy and the printer's own orientation
            copy->dmCopies = 1;
            copy->dmOrientation = d->baseOrientation;
            defaultDevMode.Set(copy);
        }
        SetLastPrinterName(pd->printer->name);
        if (!str::Eq(gSettings->printerDefaults.printer, pd->printer->name)) {
            str::ReplaceWithCopy(&gSettings->printerDefaults.printer, pd->printer->name);
            ScheduleSaveSettings();
        }
        gPdHasLast = true;
        gPdLastScale = PdScaleChoice(d);
        if (pd->advData.customScale > 0 && gPdLastScale == PrintScaleChoice::Custom) {
            gPdLastCustomScale = pd->advData.customScale;
        }
        gPdLastOffsetX = d->customOffsetX;
        gPdLastOffsetY = d->customOffsetY;
        gPdLastOrientation = pd->advData.rotation;
        if (pd->advData.scale != PrintScaleAdv::None) {
            defaultScaleAdv = pd->advData.scale;
        }

        d->pd = nullptr;
        delete d;
        if (!IsMainWindowValidAndNotClosing(win)) {
            delete pd;
            return PrintDlgResult::Cancel;
        }
        if (waitForCompletion) {
            PrintToDevice(*pd);
            delete pd;
        } else {
            PrintToDeviceOnThread(win, pd);
        }
        return PrintDlgResult::Print;
    }
    delete d;
    return result;
}

#if defined(SUMATRA_NG)
struct PrintAbortPrompt {
    MainWindow* win;
    bool waitForCompletion;
    bool selectionByDefault;
    PrintUI ui;
};

static void OnPrintAbortAnswer(PrintAbortPrompt* d, int res) {
    MainWindow* win = d->win;
    bool waitForCompletion = d->waitForCompletion;
    bool selectionByDefault = d->selectionByDefault;
    PrintUI ui = d->ui;
    delete d;
    if (res != MbRetYes || !IsMainWindowValidAndNotClosing(win)) {
        return;
    }
    PrintCurrentFileCont(win, waitForCompletion, selectionByDefault, ui);
}
#endif

void PrintCurrentFile(MainWindow* win, bool waitForCompletion, bool selectionByDefault, PrintUI ui) {
    if (!HasPermission(Perm::PrinterAccess) || !win->IsDocLoaded()) {
        return;
    }
    if (!win->printThread) {
        PrintCurrentFileCont(win, waitForCompletion, selectionByDefault, ui);
        return;
    }

    Str title = Tr("Printing in progress.");
    Str msg = Tr("Printing is still in progress. Abort and start over?");
#if defined(SUMATRA_NG)
    auto* d = new PrintAbortPrompt{win, waitForCompletion, selectionByDefault, ui};
    MsgBox(win, msg, title, MbIconWarning | MbYesNo, MkFunc1<PrintAbortPrompt, int>(OnPrintAbortAnswer, d));
#else
    uint type = MB_ICONEXCLAMATION | MB_YESNO | MbRtlReadingMaybe();
    if (MsgBox(MainWindowHwnd(win), msg, title, type) != IDNO) {
        PrintCurrentFileCont(win, waitForCompletion, selectionByDefault, ui);
    }
#endif
}

static void PrintCurrentFileCont(MainWindow* win, bool waitForCompletion, bool selectionByDefault, PrintUI ui) {
    Printer* printer = nullptr;

    if (!hasDefaults) {
        hasDefaults = true;
        if (str::EqI(gSettings->printerDefaults.printScale, StrL("fit"))) {
            defaultScaleAdv = PrintScaleAdv::Fit;
        } else if (str::EqI(gSettings->printerDefaults.printScale, StrL("stretch"))) {
            defaultScaleAdv = PrintScaleAdv::Stretch;
        } else if (str::EqI(gSettings->printerDefaults.printScale, StrL("none"))) {
            defaultScaleAdv = PrintScaleAdv::None;
        }
    }

    bool printSelection = false;
    Vec<PRINTPAGERANGE> ranges;
    Vec<SelectionOnPage>* sel;

    if (win->AsBrowser()) {
        win->AsBrowser()->PrintCurrentPage(true);
        return;
    }
    DisplayModel* dm = win->AsFixed();
    ReportIf(!dm);
    if (!dm) {
        return;
    }
    auto* engine = dm->GetEngine();
    EngineBase* pinnedEngine = nullptr;
    ReportIf(!engine);
    if (!engine) {
        return;
    }
    int rotation;
    WindowTab* tab = win->CurrentTab();
    // the print dialog needs the real total up front; no progress UI here
    EnsureFullLayout(dm);
    int nPages = dm->PageCount();
    logf("PrintCurrentFile: start wait=%d file='%s' pages=%d selection=%d\n", (int)waitForCompletion,
         engine->FilePath(), nPages, (int)(win->CurrentTab()->selectionOnPage != nullptr));

#ifndef DISABLE_DOCUMENT_RESTRICTIONS
    if (!engine->AllowsPrinting()) {
        return;
    }
#endif

    AbortPrinting(win);

    // PrinterUI = modern: the Windows 11 dialog, which runs the whole job itself
    bool wantsClassic = ui == PrintUI::Classic || PrinterUIWantsClassic();
    if (!waitForCompletion && !selectionByDefault && !wantsClassic && PrinterUIWantsModern()) {
        bool usedWin11Dialog = TryPrintCurrentFileWin11(win, MainWindowHwnd(win), defaultScaleAdv);
        logf("PrintCurrentFile: Windows 11 dialog=%d\n", (int)usedWin11Dialog);
        if (usedWin11Dialog) {
            return;
        }
    }

    // SumatraPDF's own dialog, with the live preview; -print-to and friends
    // (waitForCompletion) need the synchronous classic path
    if (!waitForCompletion && !wantsClassic) {
        PrintDlgResult res = RunSumatraPrintDialog(win, selectionByDefault, waitForCompletion);
        if (res != PrintDlgResult::SystemDialog) {
            return;
        }
        if (!IsMainWindowValidAndNotClosing(win) || !win->AsFixed()) {
            return;
        }
        // System Dialog: on to the classic one
    }

    PRINTDLGEXW pdex{};
    pdex.lStructSize = sizeof(PRINTDLGEXW);
    pdex.hwndOwner = MainWindowHwnd(win);
    pdex.Flags = PD_USEDEVMODECOPIESANDCOLLATE | PD_COLLATE;
    if (!win->CurrentTab()->selectionOnPage) {
        pdex.Flags |= PD_NOSELECTION;
    } else if (selectionByDefault) {
        pdex.Flags |= PD_SELECTION;
    }
    pdex.nCopies = 1;
    /* by default print all pages */
    pdex.nPageRanges = 1;
    pdex.nMaxPageRanges = MAXPAGERANGES;
    PRINTPAGERANGE* ppr = AllocArray<PRINTPAGERANGE>(MAXPAGERANGES);
    pdex.lpPageRanges = ppr;
    ppr->nFromPage = 1;
    ppr->nToPage = nPages;
    pdex.nMinPage = 1;
    pdex.nMaxPage = nPages;
    pdex.nStartPage = START_PAGE_GENERAL;

    Print_Advanced_Data advanced(PrintRangeAdv::All, defaultScaleAdv);
    SetPrintAdvancedDefaults(&advanced);
    HPROPSHEETPAGE hPsp = CreatePrintAdvancedPropSheet(&advanced);
    pdex.lphPropertyPages = &hPsp;
    pdex.nPropertyPages = 1;

    PrintData* pd = nullptr;
    DEVMODE* devMode = nullptr;
    // restore remembered settings
    if (defaultDevMode) {
        DEVMODE* p = defaultDevMode.Get();
        pdex.hDevMode = GlobalMemDup(p, p->dmSize + p->dmDriverExtra);
    }

    // Always hand PrintDlgEx a DEVMODE: seed one from the default printer when
    // there's no remembered one. This also seeds the Collate checkbox from the
    // PrinterDefaults.Collate setting (issue #1558). Crucially, starting from a
    // null hDevMode/hDevNames makes PrintDlgEx GlobalLock a null handle
    // internally, which crashes under ASan's GlobalLock interceptor.
    if (!pdex.hDevMode) {
        TempStr defName = GetDefaultPrinterNameTemp();
        Printer* seed = defName ? NewPrinter(defName) : nullptr;
        if (seed && seed->devMode) {
            auto* p = seed->devMode;
            pdex.hDevMode = GlobalMemDup(p, p->dmSize + p->dmDriverExtra);
        }
        delete seed;
    }

    SetDevModeCopies(pdex.hDevMode, 1);
    int collatePref = CollateDefaultPref();
    if (collatePref >= 0) {
        SetDevModeCollate(pdex.hDevMode, collatePref);
    }

    // pair the hDevMode with a matching hDevNames so the two are consistent and
    // PrintDlgEx never GlobalLocks a null handle (see the ASan note above)
    if (pdex.hDevMode && !pdex.hDevNames) {
        auto* dmp = (DEVMODE*)GlobalLock(pdex.hDevMode);
        if (dmp) {
            pdex.hDevNames = GlobalMemDevNames(dmp->dmDeviceName);
            GlobalUnlock(pdex.hDevMode);
        }
    }

    logf("PrintCurrentFile: PrintDlgEx start flags=0x%x pages=%d hDevMode=%p hDevNames=%p collate=%d\n", pdex.Flags,
         nPages, pdex.hDevMode, pdex.hDevNames, collatePref);
    HRESULT res = PrintDlgExW(&pdex);
    logf("PrintCurrentFile: PrintDlgEx result=0x%08x action=%u flags=0x%x ranges=%u hDevMode=%p hDevNames=%p\n",
         (uint)res, pdex.dwResultAction, pdex.Flags, pdex.nPageRanges, pdex.hDevMode, pdex.hDevNames);

    // PrintDlgExW pumps messages, so the window may have been closed/destroyed while the dialog was open
    if (!IsMainWindowValidAndNotClosing(win)) {
        logf("PrintCurrentFile: window closed during PrintDlgEx\n");
        free(ppr);
        GlobalFree(pdex.hDevMode);
        GlobalFree(pdex.hDevNames);
        return;
    }

    if (res != S_OK) {
        logf("PrintCurrentFile: PrintDlgEx failed, CommDlgExtendedError=0x%x\n", (uint)CommDlgExtendedError());
        PrintWarning(win, Tr("Couldn't initialize printer"), Tr("Printing problem."));
    }
    auto action = pdex.dwResultAction;
    if (action != PD_RESULT_PRINT) {
        // it's cancel or apply so silently ignore as it's not an error
        logf("PrintCurrentFile: PrintDlgEx ended without print, action=%u\n", action);
        goto Exit;
    }

    // the dialog's page ranges are for this tab's document; another file opened
    // while it was up (e.g. from Outlook) becomes the current tab
    if (win->CurrentTab() != tab) {
        logf("PrintCurrentFile: tab changed during PrintDlgEx\n");
        goto Exit;
    }

    // re-validate after modal dialog - tab/document may have changed while dialog was open
    dm = win->AsFixed();
    if (!dm) {
        goto Exit;
    }
    engine = dm->GetEngine();
    if (!engine) {
        goto Exit;
    }
    pinnedEngine = engine;
    pinnedEngine->AddRef();
    rotation = dm->GetRotation();
    // no-op if already laid out above; covers a doc swapped in while the dialog was open
    EnsureFullLayout(dm);
    nPages = dm->PageCount();

    if (!pdex.hDevNames) {
        logf("PrintCurrentFile: PrintDlgEx returned no hDevNames\n");
        PrintWarning(win, Tr("Couldn't get printer name"), Tr("Printing problem."));
        goto Exit;
    }

    {
        DEVNAMES* devNames = (DEVNAMES*)GlobalLock(pdex.hDevNames);
        if (devNames) {
            // printerInfo.pDriverName = (LPWSTR)devNames + devNames->wDriverOffset;
            WCHAR* printerName = (WCHAR*)devNames + devNames->wDeviceOffset;
            TempStr name = ToUtf8Temp(printerName);
            logf("PrintCurrentFile: selected printer='%s'\n", name);
            printer = NewPrinter(name);
            // printerInfo.pPortName = (LPWSTR)devNames + devNames->wOutputOffset;
            GlobalUnlock(pdex.hDevNames);
        }
    }

    if (!printer) {
        logf("PrintCurrentFile: couldn't create selected printer\n");
        PrintWarning(win, Tr("Couldn't initialize printer"), Tr("Printing problem."));
        goto Exit;
    }

    devMode = (DEVMODEW*)GlobalLock(pdex.hDevMode);
    if (!devMode) {
        logf("PrintCurrentFile: GlobalLock(hDevMode) failed, err=%u\n", GetLastError());
    }

    if (pdex.dwResultAction == PD_RESULT_PRINT || pdex.dwResultAction == PD_RESULT_APPLY) {
        // remember settings for this process
        if (devMode) {
            defaultDevMode.Set((DEVMODEW*)MemDup(nullptr, devMode, (size_t)(devMode->dmSize + devMode->dmDriverExtra)));
        }
        defaultScaleAdv = advanced.scale;
    }

    // a forced orientation goes to the printer too, as -print-settings
    // portrait/landscape does; after the settings are remembered above, so the
    // next dialog starts from the printer's own (#6589)
    if (devMode && advanced.rotation != PrintRotationAdv::Auto) {
        bool portrait = advanced.rotation == PrintRotationAdv::Portrait;
        devMode->dmOrientation = portrait ? DMORIENT_PORTRAIT : DMORIENT_LANDSCAPE;
        devMode->dmFields |= DM_ORIENTATION;
    }

    if (devMode && advanced.paperSourceByPageSize) {
        // let the printer pick the input tray whose paper matches the document's
        // page size, independent of the page-scaling option (issue #349). Applied
        // after the settings are remembered above so it doesn't stick to the next
        // print job in this session.
        devMode->dmDefaultSource = DMBIN_FORMSOURCE;
        devMode->dmFields |= DM_DEFAULTSOURCE;
    }

    if (devMode) {
        auto* dmCopy = (DEVMODEW*)MemDup(nullptr, devMode, (size_t)(devMode->dmSize + devMode->dmDriverExtra));
        printer->SetDevMode(dmCopy);
        GlobalUnlock(pdex.hDevMode);
    }

    if (pdex.dwResultAction != PD_RESULT_PRINT) {
        goto Exit;
    }

    if (pdex.Flags & PD_CURRENTPAGE) {
        PRINTPAGERANGE pr;
        if (pdex.nPageRanges == 1 && pdex.lpPageRanges[0].nFromPage == pdex.lpPageRanges[0].nToPage) {
            // Unified Print Dialog (which doesn't have a "Current page" option)
            // sets PD_CURRENTPAGE when the custom range contains one page (2 or 2-2)
            // with nFromPage and nToPage equal to the chosen page.
            // PD_PAGENUMS isn't set in that case.
            pr = pdex.lpPageRanges[0];
        } else {
            pr = {(DWORD)dm->CurrentPageNo(), (DWORD)dm->CurrentPageNo()};
        }
        VecAppend(ranges, pr);
    } else if (win->CurrentTab()->selectionOnPage && (pdex.Flags & PD_SELECTION)) {
        printSelection = true;
    } else if (!(pdex.Flags & PD_PAGENUMS)) {
        PRINTPAGERANGE pr = {1, (DWORD)nPages};
        VecAppend(ranges, pr);
    } else {
        ReportIf(pdex.nPageRanges <= 0);
        for (DWORD i = 0; i < pdex.nPageRanges; i++) {
            VecAppend(ranges, pdex.lpPageRanges[i]);
        }
    }

    // re-validate engine - it may have been invalidated while message boxes were shown
    dm = win->AsFixed();
    if (!dm) {
        goto Exit;
    }
    engine = dm->GetEngine();
    if (!engine) {
        goto Exit;
    }

    sel = printSelection ? win->CurrentTab()->selectionOnPage : nullptr;
    pd = new PrintData(pinnedEngine, printer, ranges, advanced, rotation, sel);
    printer = nullptr;
    pd->mirror = dm->GetMirror();
    SafeEngineRelease(&pinnedEngine);

    if (!waitForCompletion) {
        PrintToDeviceOnThread(win, pd);
    } else {
        PrintToDevice(*pd);
        delete pd;
    }

Exit:
    delete printer;
    SafeEngineRelease(&pinnedEngine);
    free(ppr);
    GlobalFree(pdex.hDevNames);
    GlobalFree(pdex.hDevMode);
}

static const struct {
    PaperFormat format;
    Str name;
    short id;
} kStandardPapers[] = {
    {PaperFormat::Letter, StrL("letter"), DMPAPER_LETTER},
    {PaperFormat::Legal, StrL("legal"), DMPAPER_LEGAL},
    {PaperFormat::Tabloid, StrL("tabloid"), DMPAPER_TABLOID},
    {PaperFormat::Statement, StrL("statement"), DMPAPER_STATEMENT},
    {PaperFormat::A2, StrL("A2"), DMPAPER_A2},
    {PaperFormat::A3, StrL("A3"), DMPAPER_A3},
    {PaperFormat::A4, StrL("A4"), DMPAPER_A4},
    {PaperFormat::A5, StrL("A5"), DMPAPER_A5},
    {PaperFormat::A6, StrL("A6"), DMPAPER_A6},
};

static short GetPaperSize(EngineBase* engine, int pageNo) {
    RectF mediabox = engine->PageMediabox(pageNo);
    SizeF size = engine->Transform(mediabox, pageNo, 1.0f / engine->fileDPI, 0).Size();
    PaperFormat format = GetPaperFormatFromSizeApprox(size);
    for (const auto& paper : kStandardPapers) {
        if (paper.format == format) {
            return paper.id;
        }
    }
    return 0;
}

// set the DEVMODE paper size to match a specific page, for mixed page size
// documents (issue #533). Uses a standard paper kind when the page matches one,
// otherwise a custom paper size (in tenths of a millimeter).
static void SetDevModePaperSizeForPage(DEVMODEW* devMode, EngineBase* engine, int pageNo) {
    short ps = GetPaperSize(engine, pageNo);
    if (ps != 0) {
        devMode->dmPaperSize = ps;
        devMode->dmFields |= DM_PAPERSIZE;
        devMode->dmFields &= ~(DM_PAPERLENGTH | DM_PAPERWIDTH);
        return;
    }
    // non-standard size: size in tenths of a millimeter. Normalize to portrait
    // (width <= length), like the standard paper kinds above, so that landscape
    // pages are handled by the auto-rotation logic rather than landscape paper.
    RectF mediabox = engine->PageMediabox(pageNo);
    SizeF size = engine->Transform(mediabox, pageNo, 254.0f / engine->fileDPI, 0).Size();
    float w = size.dx, h = size.dy;
    if (w > h) {
        std::swap(w, h);
    }
    devMode->dmPaperSize = 0;
    devMode->dmPaperWidth = (short)w;
    devMode->dmPaperLength = (short)h;
    devMode->dmFields |= DM_PAPERSIZE | DM_PAPERLENGTH | DM_PAPERWIDTH;
}

static short GetStandardPaperByName(Str paperName) {
    for (const auto& paper : kStandardPapers) {
        if (str::EqI(paperName, paper.name)) {
            return paper.id;
        }
    }
    return 0;
}

// wantedName can be a paper name, like "A6" or number for DMPAPER_* contstants like DMPAPER_LETTER
static short GetPaperByName(Printer* printer, Str wantedName) {
    auto* devMode = printer->devMode;

    TempStr name = str::DupTemp(wantedName);
    str::TrimWSInPlace(name, str::TrimOpt::Both);
    int nameLen = len(name);
    Str wanted = name;
    if (nameLen >= 2 && name.s[0] == '"' && name.s[nameLen - 1] == '"') {
        name.s[nameLen - 1] = '\0';
        wanted = Str(name.s + 1);
    }

    int n = printer->nPaperSizes;
    for (int i = 0; i < n; i++) {
        Str paperName = printer->paperNames[i];
        if (str::EqIS(wanted, paperName)) {
            return (short)printer->papers[i];
        }
        // e.g. "A3" matches driver names like "A3 297 x 420 mm"
        int wantedLen = len(wanted);
        if (wantedLen > 0 && str::StartsWithI(paperName, wanted)) {
            char next = paperName.s[wantedLen];
            if (next == '\0' || next == ' ') {
                return (short)printer->papers[i];
            }
        }
    }

    // alternatively allow indicating the paper directly by number
    uint paperId = 0;
    if (!str::IsNull(str::Parse(wanted, "%u%$", &paperId))) {
        return (short)paperId;
    }

    short standard = GetStandardPaperByName(wanted);
    if (standard != 0) {
        return standard;
    }
    return devMode->dmPaperSize;
}

static short GetPaperKind(Str kindName) {
    uint kind;
    if (!str::IsNull(str::Parse(kindName, "%u%$", &kind))) {
        return (short)kind;
    }
    return DMPAPER_USER;
}

static short GetPaperSourceByName(Printer* printer, Str binName) {
    auto* devMode = printer->devMode;
    // "auto" lets the printer pick the input tray whose paper matches the
    // document's page size (matches Adobe's "Choose paper source by PDF page
    // size"; issues #349, #534)
    if (str::EqIS(binName, StrL("auto"))) {
        return DMBIN_FORMSOURCE;
    }
    if (!(devMode->dmFields & DM_DEFAULTSOURCE)) {
        return devMode->dmDefaultSource;
    }
    int n = printer->nBins;
    if (n == 0) {
        return devMode->dmDefaultSource;
    }
    for (int i = 0; i < n; i++) {
        Str currName = printer->binNames[i];
        if (str::EqIS(currName, binName)) {
            return (short)printer->bins[i];
        }
    }
    uint count = 0;
    // alternatively allow indicating the paper bin directly by number
    if (!str::IsNull(str::Parse(binName, "%u%$", &count))) {
        return (short)count;
    }
    return devMode->dmDefaultSource;
}

// the -print-settings token that disables honoring a PDF's /ViewerPreferences
// print defaults (issue #534)
static Str kIgnorePdfPrintSettingsToken = StrL("ignore-pdf-print-settings");

static bool PrintSettingsHaveToken(Str settings, Str token) {
    if (len(settings) == 0) {
        return false;
    }
    StrVec list;
    Split(&list, settings, StrL(","), true);
    for (Str s : list) {
        if (str::EqI(s, token)) {
            return true;
        }
    }
    return false;
}

// apply the print defaults from a PDF's /ViewerPreferences (issue #534) to the
// DEVMODE and advanced data. These are defaults only: any explicit value in
// -print-settings is applied afterwards and overrides them.
static void ApplyPdfViewerPrintPrefs(const PdfViewerPrintPrefs& prefs, DEVMODEW* devMode,
                                     Print_Advanced_Data& advanced) {
    if (prefs.hasPickTrayByPdfSize && prefs.pickTrayByPdfSize) {
        // PickTrayByPDFSize: let the printer pick the tray by page size
        devMode->dmDefaultSource = DMBIN_FORMSOURCE;
        devMode->dmFields |= DM_DEFAULTSOURCE;
    }
    if (prefs.hasNumCopies && prefs.numCopies >= 1) {
        short copies = (short)std::min(prefs.numCopies, 9999);
        devMode->dmCopies = copies;
        devMode->dmFields |= DM_COPIES;
    }
    if (prefs.hasDuplex) {
        if (prefs.duplex == PdfDuplexPref::Simplex) {
            devMode->dmDuplex = DMDUP_SIMPLEX;
        } else if (prefs.duplex == PdfDuplexPref::FlipShortEdge) {
            devMode->dmDuplex = DMDUP_HORIZONTAL;
        } else if (prefs.duplex == PdfDuplexPref::FlipLongEdge) {
            devMode->dmDuplex = DMDUP_VERTICAL;
        }
        devMode->dmFields |= DM_DUPLEX;
    }
    if (prefs.hasPrintScaling && prefs.printScalingNone) {
        // PrintScaling /None means print at the original size (no scaling)
        advanced.scale = PrintScaleAdv::None;
    }
}

static void ApplyPrintSettings(Printer* printer, Str settings, int pageCount, Vec<PRINTPAGERANGE>& ranges,
                               Print_Advanced_Data& advanced) {
    auto* devMode = printer->devMode;

    StrVec rangeList;
    if (settings) {
        Split(&rangeList, settings, StrL(","), true);
    }

    for (Str s : rangeList) {
        int val, val2;
        PRINTPAGERANGE pr{};
        if (str::EqI(s, StrL("last"))) {
            pr.nFromPage = pr.nToPage = (DWORD)pageCount;
            VecAppend(ranges, pr);
        } else if (!str::IsNull(str::Parse(s, "%d-%d%$", &val, &val2))) {
            int from = val;
            int to = val2;
            if (from < 0) {
                from = pageCount + from + 1;
            }
            if (to < 0) {
                to = pageCount + to + 1;
            }
            pr.nFromPage = limitValue((DWORD)from, (DWORD)1, (DWORD)pageCount);
            pr.nToPage = limitValue((DWORD)to, (DWORD)1, (DWORD)pageCount);
            VecAppend(ranges, pr);
        } else if (!str::IsNull(str::Parse(s, "%d%$", &val))) {
            if (val < 0) {
                val = pageCount + val + 1;
            }
            pr.nFromPage = pr.nToPage = limitValue((DWORD)val, (DWORD)1, (DWORD)pageCount);
            VecAppend(ranges, pr);
        } else if (str::EqI(s, StrL("even"))) {
            advanced.range = PrintRangeAdv::Even;
        } else if (str::EqI(s, StrL("odd"))) {
            advanced.range = PrintRangeAdv::Odd;
        } else if (str::EqI(s, StrL("noscale"))) {
            advanced.scale = PrintScaleAdv::None;
        } else if (str::EqI(s, StrL("shrink"))) {
            advanced.scale = PrintScaleAdv::Shrink;
        } else if (str::EqI(s, StrL("fit"))) {
            advanced.scale = PrintScaleAdv::Fit;
        } else if (str::EqI(s, StrL("stretch"))) {
            advanced.scale = PrintScaleAdv::Stretch;
        } else if (str::EqI(s, StrL("portrait"))) {
            advanced.rotation = PrintRotationAdv::Portrait;
            devMode->dmOrientation = DMORIENT_PORTRAIT;
            devMode->dmFields |= DM_ORIENTATION;
        } else if (str::EqI(s, StrL("landscape"))) {
            advanced.rotation = PrintRotationAdv::Landscape;
            devMode->dmOrientation = DMORIENT_LANDSCAPE;
            devMode->dmFields |= DM_ORIENTATION;
        } else if (str::EqI(s, StrL("disable-auto-rotation"))) {
            advanced.autoRotate = false;
        } else if (str::TrimPrefixI(s, StrL("rotate="))) {
            // extra rotation of the printout in degrees: 90, 180 or 270 (#1246)
            int deg = 0;
            if (!str::IsNull(str::Parse(s, "%d%$", &deg))) {
                deg = ((deg % 360) + 360) % 360;
                if (deg == 90 || deg == 180 || deg == 270) {
                    advanced.extraRotation = deg;
                }
            }
        } else if (str::TrimPrefixI(s, StrL("dpi="))) {
            float dpi = 0;
            if (!str::IsNull(str::Parse(s, "%f%$", &dpi)) && dpi > 0) {
                advanced.dpiOverride = dpi;
            }
        } else if (str::EqI(s, StrL("center"))) {
            advanced.centerHorizontally = true;
        } else if (!str::IsNull(str::Parse(s, "%dx%$", &val))) {
            if (val < 0) {
                val = 1;
            }
            if (val > 9999) {
                logf("limiting number of print copies from %d to %d\n", val, 9999);
                val = 9999;
            }
            devMode->dmCopies = (short)val;
            devMode->dmFields |= DM_COPIES;
        } else if (str::EqI(s, StrL("simplex"))) {
            devMode->dmDuplex = DMDUP_SIMPLEX;
            devMode->dmFields |= DM_DUPLEX;
        } else if (str::EqI(s, StrL("duplex")) || str::EqI(s, StrL("duplexlong"))) {
            devMode->dmDuplex = DMDUP_VERTICAL;
            devMode->dmFields |= DM_DUPLEX;
        } else if (str::EqI(s, StrL("duplexshort"))) {
            devMode->dmDuplex = DMDUP_HORIZONTAL;
            devMode->dmFields |= DM_DUPLEX;
        } else if (str::EqI(s, StrL("color"))) {
            devMode->dmColor = DMCOLOR_COLOR;
            devMode->dmFields |= DM_COLOR;
        } else if (str::EqI(s, StrL("monochrome"))) {
            devMode->dmColor = DMCOLOR_MONOCHROME;
            devMode->dmFields |= DM_COLOR;
        } else if (str::EqI(s, StrL("collate"))) {
            devMode->dmCollate = DMCOLLATE_TRUE;
            devMode->dmFields |= DM_COLLATE;
        } else if (str::EqI(s, StrL("nocollate"))) {
            devMode->dmCollate = DMCOLLATE_FALSE;
            devMode->dmFields |= DM_COLLATE;
        } else if (str::TrimPrefixI(s, StrL("bin="))) {
            devMode->dmDefaultSource = GetPaperSourceByName(printer, s);
            devMode->dmFields |= DM_DEFAULTSOURCE;
        } else if (str::TrimPrefixI(s, StrL("paper="))) {
            float mmW = 0, mmH = 0;
            if (str::EqI(s, StrL("auto"))) {
                // set the paper size per page from the document's page size, for
                // mixed page size documents (issue #533)
                advanced.perPagePaperSize = true;
            } else if (!str::IsNull(str::Parse(s, "%fmm x %fmm%$", &mmW, &mmH)) && mmW > 0 && mmH > 0) {
                // custom paper size specified as dimensions e.g. "paper=76mm x 130mm"
                // SetCustomPaperSize expects tenths of a millimeter
                SizeF size(mmW * 10.f, mmH * 10.f);
                SetCustomPaperSize(printer, size);
            } else {
                devMode->dmPaperSize = GetPaperByName(printer, s);
                devMode->dmFields |= DM_PAPERSIZE;
            }
        } else if (str::TrimPrefixI(s, StrL("paperkind="))) {
            // alternatively allow indicating the paper kind directly by number
            devMode->dmPaperSize = GetPaperKind(s);
            devMode->dmFields |= DM_PAPERSIZE;
        } else if (str::TrimPrefixI(s, StrL("output="))) {
            str::ReplaceWithCopy(&printer->output, s);
        } else if (str::TrimPrefixI(s, StrL("docname="))) {
            str::ReplaceWithCopy(&printer->docName, s);
        } else if (str::EqI(s, kIgnorePdfPrintSettingsToken)) {
            // handled before ApplyPrintSettings (see PrintFile2); ignore here
        }
    }

    if (len(ranges) == 0) {
        PRINTPAGERANGE pr = {1, (DWORD)pageCount};
        VecAppend(ranges, pr);
    }
}

static short DetectPrinterPaperSize(EngineBase* engine, Printer* printer) {
    // get size of first page in tenths of a millimeter in portrait mode
    RectF mediabox = engine->PageMediabox(1);
    SizeF size = engine->Transform(mediabox, 1, 254.0f / engine->fileDPI, 0).Size();
    Size sizeP = NormalizePaperSize(Size((int)size.dx, (int)size.dy));

    int n = printer->nPaperSizes;
    auto* sizes = printer->paperSizes;
    // find equivalent paper size with 1mm tolerance
    for (int i = 0; i < n; i++) {
        POINT sz = sizes[i];
        Size pSizeP = NormalizePaperSize(Size(sz.x, sz.y));
        if (abs(sizeP.dx - pSizeP.dx) <= 10 && abs(sizeP.dy - pSizeP.dy) <= 10) {
            return (short)printer->papers[i];
        }
    }
    return 0;
}

// let the driver validate and canonicalize the devmode; returns false if the
// driver rejects it (e.g. doesn't support a custom paper size, see issue #2188)
static bool ValidateDevMode(Printer* printer) {
    WCHAR* nameW = CWStrTemp(printer->name);
    HANDLE hPrinter = nullptr;
    if (!OpenPrinterW(nameW, &hPrinter, nullptr)) {
        return false;
    }
    LONG ret =
        DocumentPropertiesW(nullptr, hPrinter, nameW, printer->devMode, printer->devMode, DM_IN_BUFFER | DM_OUT_BUFFER);
    ClosePrinter(hPrinter);
    return ret == IDOK;
}

static bool SetPrinterCustomPaperSizeForEngine(EngineBase* engine, Printer* printer) {
    // get size of first page in tenths of a millimeter
    RectF mediabox = engine->PageMediabox(1);
    SizeF size = engine->Transform(mediabox, 1, 254.0f / engine->fileDPI, 0).Size();

    auto* devMode = printer->devMode;
    size_t devModeSize = devMode->dmSize + devMode->dmDriverExtra;
    char* backup = (char*)MemDup(GetTempArena(), devMode, devModeSize);
    SetCustomPaperSize(printer, size);
    if (ValidateDevMode(printer)) {
        return true;
    }
    // the driver doesn't support this custom paper size; many printers
    // (e.g. laser printers with fixed paper trays) don't and would create
    // a print job that never prints (issue #2188)
    memcpy(devMode, backup, devModeSize);
    return false;
}

PrintResult PrintFile2(EngineBase* engine, Str printerName, bool displayErrors, Str settings) {
    bool ok = false;
    Printer* printer = nullptr;

    if (!HasPermission(Perm::PrinterAccess)) {
        return PrintResult::NoPermission;
    }

#ifndef DISABLE_DOCUMENT_RESTRICTIONS
    if (engine && !engine->AllowsPrinting()) {
        MessageBoxWarningCond(displayErrors, Tr("Cannot print this file"), Tr("Printing problem."));
        logf("PrintFile2: printing not allowed by the document\n");
        return PrintResult::PrintingNotAllowed;
    }
#endif

    if (!engine) {
        MessageBoxWarningCond(displayErrors, Tr("Cannot print this file"), Tr("Printing problem."));
        logf("PrintFile2: engine is null\n");
        return PrintResult::CannotLoadFile;
    }

    logf("PrintFile2: file: '%s', printer: '%s'\n", engine->FilePath(), printerName);

    if (printerName) {
        printer = NewPrinter(printerName);
    } else {
        TempStr defName = GetDefaultPrinterNameTemp();
        if (len(defName) == 0) {
            logf("PrintFile: GetDefaultPrinterName() failed\n");
            return PrintResult::PrinterNotFound;
        }
        printer = NewPrinter(defName);
    }

    if (!printer) {
        TempStr msg = fmt(Tr("Printer '%s' doesn't exist").s, printerName);
        MessageBoxWarningCond(displayErrors, msg, Tr("Printing problem."));
        return PrintResult::PrinterNotFound;
    }

    // set paper size to match the size of the document's first page
    // (will be overridden by any paper= value in -print-settings)
    auto* devMode = printer->devMode;
    short printerDefaultPaper = devMode->dmPaperSize;
    devMode->dmPaperSize = GetPaperSize(engine);
    {
        Print_Advanced_Data advanced;
        SetPrintAdvancedDefaults(&advanced);
        Vec<PRINTPAGERANGE> ranges;

        // apply print defaults from the PDF's /ViewerPreferences (issue #534),
        // unless the caller opted out. Done before ApplyPrintSettings so that an
        // explicit -print-settings value overrides the PDF's default.
        if (!PrintSettingsHaveToken(settings, kIgnorePdfPrintSettingsToken)) {
            PdfViewerPrintPrefs prefs;
            if (GetPdfViewerPrintPrefs(engine, prefs)) {
                ApplyPdfViewerPrintPrefs(prefs, devMode, advanced);
            }
        }

        ApplyPrintSettings(printer, settings, engine->PageCount(), ranges, advanced);

        if (advanced.rotation == PrintRotationAdv::Auto && devMode->dmPaperSize == 0) {
            devMode->dmPaperSize = DetectPrinterPaperSize(engine, printer);
            if (devMode->dmPaperSize) {
                devMode->dmFields |= DM_PAPERSIZE;
            } else if (!SetPrinterCustomPaperSizeForEngine(engine, printer)) {
                // can't print on paper matching the document's page size;
                // print on the printer's default paper and rely on scaling
                // (shrink by default) to fit the page (issue #2188)
                devMode->dmPaperSize = printerDefaultPaper;
            }
        }

        // takes ownership of printer
        PrintData pd(engine, printer, ranges, advanced);
        ok = PrintToDevice(pd);
        if (!ok) {
            logf("PrintToDevice: failed\n");
            MessageBoxWarningCond(displayErrors, Tr("Couldn't initialize printer"), Tr("Printing problem."));
        }
    }
    if (!ok) {
        return PrintResult::PrintFailed;
    }
    logf("PrintFile2: finished ok\n");
    return PrintResult::Ok;
}

PrintResult PrintFile(Str fileName, Str printerName, bool displayErrors, Str settings) {
    logf("PrintFile: file: '%s', printer: '%s'\n", fileName, printerName);
    fileName = path::NormalizeTemp(fileName);
    EngineBase* engine = CreateEngineFromFile(fileName, nullptr, true);
    if (!engine) {
        TempStr msg = fmt("Couldn't open file '%s' for printing", fileName);
        MessageBoxWarningCond(displayErrors, msg, Tr("Error"));
        return PrintResult::CannotLoadFile;
    }
    PrintResult res = PrintFile2(engine, printerName, displayErrors, settings);
    SafeEngineRelease(&engine);
    logf("PrintFile: finished, result: %d\n", (int)res);
    return res;
}

#endif
