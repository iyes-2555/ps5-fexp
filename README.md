# PS5 File Explorer (.elf payload)

A standalone payload for an **already-jailbroken** PS5 that lets you browse,
download, upload and manage files. It runs as an ELF on the console, with no
browser page and no internet needed, only your local network.

## Build

You need [ps5-payload-sdk](https://github.com/ps5-payload-dev/sdk) installed.

```sh
export PS5_PAYLOAD_SDK=/opt/ps5-payload-sdk   # wherever you installed it
make
```

Output: `ps5-fileexplorer.elf`

## Run

1. Jailbreak the console as you normally do and start your ELF loader.
2. Send the payload to the loader's port (commonly 9021, check yours):

   ```sh
   nc -q0 <ps5-ip> 9021 < ps5-fileexplorer.elf
   ```

   A notification appears on the console: *File Explorer listening on port 9030*.
3. On your PC, on the same network:

   ```sh
   python3 ps5explorer.py <ps5-ip>
   ```

   ```
   ps5> cd /data
   ps5> ls
   ps5> get "some file.txt"
   ps5> put ./local.bin remote.bin
   ps5> cat notes.txt
   ```

   Raw `nc <ps5-ip> 9030` also works for browsing (`ls`, `cd`, `cat`, `stat`).

Your PS5's IP is under Settings > Network > View Connection Status.

## "Installing" it

PS5 payloads are not installed like apps. The ELF lives in memory until the
console restarts. To avoid resending it every boot, use the autoload feature
of your loader (etaHEN, ps5_autoload, etc.) and follow its docs for where to
place the file.

## Commands

`pwd  cd  ls  stat  get  cat  put  mkdir  rm  rmdir  mv  help  quit`

## Safety

Writes (`put`, `mkdir`, `rm`, `rmdir`, `mv`) are only allowed under `/data`,
`/mnt/usb0-7` and `/mnt/ext0-1`. Reading is allowed everywhere. This is a guard
rail against typos on a console where a wrong delete can cause real trouble,
not a security boundary. To lift it, uncomment `-DALLOW_ALL_WRITES` in the
Makefile (at your own risk).

The server has **no authentication**. Only run it on a network you trust and
close it (restart the console or reload your loader) when you're done.

## Status

The server logic and PC client were tested on a normal Linux machine (listing,
navigation, uploads and downloads checked byte-for-byte, write guard, path
handling). It has **not** been compiled against the PS5 SDK or run on a real
console, so expect to fix small things (a header or an SDK-specific call).
