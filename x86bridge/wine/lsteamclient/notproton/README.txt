This directory is copied from NotProton (https://github.com/NotProtonNot/NotProton),
commit 927eb54dc0759cb3f32fa9c213455010c13a7742. It is NotProton's macOS port of
Valve's lsteamclient from Proton, unchanged apart from an attribution comment at the
top of each file.

  steamclient_main.c
    https://github.com/NotProtonNot/NotProton/blob/927eb54dc0759cb3f32fa9c213455010c13a7742/lsteamclient/steamclient_main.c
  unix_steam_input_manual.cpp
    https://github.com/NotProtonNot/NotProton/blob/927eb54dc0759cb3f32fa9c213455010c13a7742/lsteamclient/unix_steam_input_manual.cpp
  unixlib.cpp
    https://github.com/NotProtonNot/NotProton/blob/927eb54dc0759cb3f32fa9c213455010c13a7742/lsteamclient/unixlib.cpp
  serialized005.patch
    https://github.com/NotProtonNot/NotProton/blob/927eb54dc0759cb3f32fa9c213455010c13a7742/lsteamclient/serialized005.patch
  steamworks_sdk_165x/isteamnetworkingsocketsserialized.h
    https://github.com/NotProtonNot/NotProton/blob/927eb54dc0759cb3f32fa9c213455010c13a7742/lsteamclient/steamworks_sdk_165x/isteamnetworkingsocketsserialized.h
  LICENSE
    https://github.com/NotProtonNot/NotProton/blob/927eb54dc0759cb3f32fa9c213455010c13a7742/LICENSE.lsteamclient

The three source files replace Valve's files of the same name in Proton's
lsteamclient. ../assemble.py puts the tree together the way NotProton's
lsteamclient/fetch.sh does, and applies our own ../wow64-pointers.patch and
../unix-libs.patch on top.
