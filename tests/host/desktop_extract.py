#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 szaaamerik and RedNavi contributors
"""Cuts the second desktop's provider and pointer out of kern_probe.cpp, and what RedNaviFB says about its screen out of kern_fb.cpp, unchanged, for desktop_test.cpp."""
import re
import sys
from pathlib import Path

PROBE = (r'^class RedNaviDisplayHead : public IOService \{\n.*?^\};\n',
         r'^bool RedNaviProbe::cursorActive\([^\n]*\{\n.*?^\}\n',
         r'^static constexpr uint32_t kRNHubpStep[^\n]*\n^static constexpr uint32_t kRNDppStep[^\n]*\n',
         r'^void RedNaviProbe::cursorProgram\([^\n]*\{\n.*?^\}\n',
         r'^void RedNaviProbe::cursorSnapshot\([^\n]*\{\n.*?^\}\n',
         r'^IOReturn RedNaviProbe::cursorImage\([^\n]*\{\n.*?^\}\n',
         r'^IOReturn RedNaviProbe::cursorState\([^\n]*\{\n.*?^\}\n',
         r'^class RedNaviHead : public RedNaviDisplayHead \{\n.*?^\};\n',
         r'^unsigned RedNaviProbe::dpTries\([^\n]*\{\n.*?^\}\n',
         r'^void RedNaviProbe::headMake\([^\n]*\{\n.*?^\}\n',
         r'^void RedNaviProbe::headPublish\([^\n]*\{\n.*?^\}\n',
         r'^unsigned RedNaviProbe::firstModes\([^\n]*\{\n.*?^\}\n',
         r'^void RedNaviProbe::headList\([^\n]*\{\n.*?^\}\n',
         r'^void RedNaviProbe::listPublish\([^\n]*\{\n.*?^\}\n',
         r'^void RedNaviProbe::headShowMode\([^\n]*\{\n.*?^\}\n')
FIRST_LIST = r'^    uint32_t dual = 0;\n    rateList = .*?^    if \(rateList\) nModes = firstModes\(list\);\n'
PRESENT = r'^                if \(\(in->surface & 0xFFFE0000u\) == 0xFFFC0000u.*?^                \}\n'
FB = (r'^    static AMDRedNaviFB \*screens\[2\];\n.*?^    void close\(\)[^\n]*\{\n.*?^    \}\n',
      r'^    OSData \*providerEdid\([^\n]*\{\n.*?^    \}\n',
      r'^    bool hasDDCConnect\([^\n]*\{\n.*?^    \}\n',
      r'^    IOReturn getDDCBlock\([^\n]*\{\n.*?^    \}\n')


def cut(path, *patterns):
    source, out = Path(path).read_text(), []
    for pattern in patterns:
        found = re.findall(pattern, source, re.M | re.S)
        if len(found) != 1:
            sys.exit(f'{pattern}: found {len(found)} times in {path}')
        out += found
    return '\n'.join(out)


probe = 'RedNavi/kern_probe.cpp'
Path(sys.argv[1]).write_text(cut(probe, *PROBE) + 'void RedNaviProbe::firstScreenList(rn_dual::ListMode *list, unsigned &nModes) {\n' + cut(probe, FIRST_LIST) + '}\n'
                             + 'IOReturn Client::present(const rn_uc_present *in) {\n    IOReturn rc = kIOReturnBadArgument;\n    do {\n' + cut(probe, PRESENT) + '    } while (0);\n    return rc;\n}\n')
Path(sys.argv[2]).write_text(cut('RedNaviFB/kern_fb.cpp', *FB))
Path(sys.argv[3]).write_text(cut(probe, r'^    uint64_t cursorOff\([^\n]*\n'))
