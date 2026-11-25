# Where the proxy's files lie in a client folder.
# Since 2026-10-12 (the owner: "all the data that belongs to it, above all the shaders, into a
# sub-folder") everything is in the folder cmproxy of the game folder: cmproxy.dll, its shaders,
# cmproxy.ini, cmproxy.log and what a run writes (frame files, burst and shadow pictures). The
# DLL takes all its paths from where it lies itself, so nothing in it had to change; dlls.txt names
# it as cmproxy\cmproxy.dll. Before that all of it lay next to WoW.exe - a client still laid out
# that way (no folder yet) is read where its files are.
import os

FOLDER = 'cmproxy'


def home(client):
    new = os.path.join(client, FOLDER)
    return new if os.path.isdir(new) else client
