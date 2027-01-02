"""file-size.py GIB: MiB of the file that holds the signed system image and a data volume of that size (image, guard of 4 MiB, store with header and bitmap)"""
import sys; from pathlib import Path
image=(Path(__file__).resolve().parents[1]/'system/darwin.img').stat().st_size//4096; pages=int(sys.argv[1])*2**18; print(-(-(image+1024+1+(pages+32767)//32768+pages)//256))
