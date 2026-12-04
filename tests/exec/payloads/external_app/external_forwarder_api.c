// SPDX-License-Identifier: GPL-3.0-or-later
int _fltused = 1;

__declspec(dllexport) unsigned int ExtForwarderLocalPing(unsigned int v) {
    return v ^ 0x46574439u;
}
