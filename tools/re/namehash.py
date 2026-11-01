"""The game's 64-bit name hash: lowercase, then h = h * 101 + byte, from 0.
usage: namehash.py name [name...]"""
import sys

def namehash(name: str) -> int:
    h = 0
    for c in name.lower().encode():
        h = (h * 101 + c) & 0xFFFFFFFFFFFFFFFF
    return h

if __name__ == "__main__":
    for n in sys.argv[1:]:
        print(f"{namehash(n):016x} {n}")
