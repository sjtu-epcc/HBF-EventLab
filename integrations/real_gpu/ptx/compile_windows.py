"""Compatibility entry for previously configured Windows build trees."""
from compile_cuda import main

if __name__ == "__main__":
    raise SystemExit(main())
