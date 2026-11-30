"""Replace the program icon of a built exe in place, without rebuilding (Win32 UpdateResource): for trying an icon on
DotR.exe / DotR_GUI.exe or a copy of one. Only the resource section changes. Explorer caches icons by path, so a
changed exe may keep showing its old icon there until the cache refreshes (ie4uinit.exe -show, or restart Explorer).
    py loader/set_icon.py <exe> <ico>"""
import ctypes, os, struct, sys
from ctypes import wintypes as W

RT_ICON, RT_GROUP_ICON = 3, 14
k = ctypes.WinDLL('kernel32', use_last_error=True)
k.LoadLibraryExW.restype = W.HMODULE
k.LoadLibraryExW.argtypes = [W.LPCWSTR, W.HANDLE, W.DWORD]
k.FreeLibrary.argtypes = [W.HMODULE]
k.BeginUpdateResourceW.restype = W.HANDLE
k.BeginUpdateResourceW.argtypes = [W.LPCWSTR, W.BOOL]
k.UpdateResourceW.argtypes = [W.HANDLE, ctypes.c_void_p, ctypes.c_void_p, W.WORD, ctypes.c_void_p, W.DWORD]
k.EndUpdateResourceW.argtypes = [W.HANDLE, W.BOOL]
NAMEPROC = ctypes.WINFUNCTYPE(W.BOOL, W.HMODULE, ctypes.c_void_p, ctypes.c_void_p, ctypes.c_void_p)
LANGPROC = ctypes.WINFUNCTYPE(W.BOOL, W.HMODULE, ctypes.c_void_p, ctypes.c_void_p, W.WORD, ctypes.c_void_p)
k.EnumResourceNamesW.argtypes = [W.HMODULE, ctypes.c_void_p, NAMEPROC, ctypes.c_void_p]
k.EnumResourceLanguagesW.argtypes = [W.HMODULE, ctypes.c_void_p, ctypes.c_void_p, LANGPROC, ctypes.c_void_p]


def check(ok, what):
    if not ok:
        sys.exit('%s failed (Windows error %d)' % (what, ctypes.get_last_error()))


def icon_resources(exe):
    """(type, id, language) of every icon and icon-group resource in `exe`."""
    found = []
    h = k.LoadLibraryExW(exe, None, 0x2)          # LOAD_LIBRARY_AS_DATAFILE
    check(h, 'opening ' + exe)
    lang_cb = LANGPROC(lambda m, t, n, lang, p: found.append((t, n, lang)) or True)

    def name_cb(m, t, n, p):
        if n >= 0x10000:
            sys.exit('icon resources with string names are not handled')
        k.EnumResourceLanguagesW(m, t, n, lang_cb, None)
        return True
    name_cb = NAMEPROC(name_cb)
    for t in (RT_ICON, RT_GROUP_ICON):
        k.EnumResourceNamesW(h, t, name_cb, None)
    k.FreeLibrary(h)
    return found


def set_icon(exe, ico):
    exe = os.path.abspath(exe)                     # LoadLibraryEx does not take relative paths with '/'
    old = icon_resources(exe)
    groups = [r for r in old if r[0] == RT_GROUP_ICON]
    gid, lang = (groups[0][1], groups[0][2]) if groups else (1, 0x409)
    d = open(ico, 'rb').read()
    reserved, kind, n = struct.unpack_from('<HHH', d, 0)
    if reserved != 0 or kind != 1:
        sys.exit(ico + ' is not an .ico file')
    images, group = [], struct.pack('<HHH', 0, 1, n)  # the group: the .ico directory with resource ids for offsets
    for i in range(n):
        w, h, colors, res, planes, bpp, size, off = struct.unpack_from('<BBBBHHII', d, 6 + 16 * i)
        images.append(d[off:off + size])
        group += struct.pack('<BBBBHHIH', w, h, colors, res, planes, bpp, size, i + 1)
    u = k.BeginUpdateResourceW(exe, False)
    check(u, 'opening %s for update' % exe)
    for t, rid, lg in old:                         # drop the old icon so no stale images stay behind
        check(k.UpdateResourceW(u, t, rid, lg, None, 0), 'removing an old icon resource')
    for i, img in enumerate(images):
        b = ctypes.create_string_buffer(img, len(img))
        check(k.UpdateResourceW(u, RT_ICON, i + 1, lang, b, len(img)), 'adding an icon image')
    b = ctypes.create_string_buffer(group, len(group))
    check(k.UpdateResourceW(u, RT_GROUP_ICON, gid, lang, b, len(group)), 'adding the icon group')
    check(k.EndUpdateResourceW(u, False), 'writing ' + exe)
    print('%s: icon from %s (%d sizes)' % (exe, ico, n))


if __name__ == '__main__':
    if len(sys.argv) != 3:
        sys.exit(__doc__)
    set_icon(sys.argv[1], sys.argv[2])
