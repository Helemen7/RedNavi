#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-only
# Copyright (c) 2026 szaaamerik and RedNavi contributors
"""Cuts functions of the kext out of kern_probe.cpp, unchanged: the ones dual_train_test.cpp runs, or the ones named after the output file."""
import re
import sys
from pathlib import Path

NAMES = ('auxTransfer', 'dmubSend', 'dpcdWrite', 'dpcdRead', 'dpTx', 'dpTrain', 'dpStep', 'settle', 'dpArrive', 'dpAuxPads', 'dualTrainOnce', 'dualTxOff', 'dualGuard', 'dualLink', 'dualChoose', 'hpdSensed', 'dualPair', 'headWork', 'dualAgain', 'dualTrain',
         'dualPrimary', 'hdmiCmd', 'dualHdmiAdmit', 'dualHdmiOn', 'dualPipeOn', 'dualPlaneOn', 'dualStop', 'headSetHz', 'dualPicture', 'dualDesktop', 'dualDesktopStart', 'dualAuto', 'powerChange', 'dpClocked', 'setModeLive', 'hdmiHotplug', 'headConnected', 'primaryConnected',
         'dpModeIndex', 'dpTries', 'dpFirstSetRate', 'dpFirstPublish', 'dpFirstArrived', 'dpFirstRestore', 'dpFirstRateLive',
         'headRelight', 'hdmiFirstSetRate', 'head2Use', 'dpFirstAdopt', 'firstModes', 'hdmiFirstMonitor', 'headList')
source = Path('RedNavi/kern_probe.cpp').read_text()
out = []
for name in sys.argv[2:] or NAMES:
    found = re.findall(r'^[\w:]+ RedNaviProbe::' + name + r'\([^\n]*\) ?(?:const )?\{\n.*?^\}\n', source, re.M | re.S)
    if len(found) != 1:
        sys.exit(f'{name}: found {len(found)} times in kern_probe.cpp')
    out += found
Path(sys.argv[1]).write_text('\n'.join(out))
