"""CMpcVideoRenderer::Init must carry the player's window state across recreation."""
from pathlib import Path

repo = Path(__file__).resolve().parents[2]
source = (repo / "Source" / "VideoRenderer.cpp").read_text(encoding="utf-8")
start = source.index("HRESULT CMpcVideoRenderer::Init(")
init = source[start:source.index("\n}", start)]

save = init.index("m_VideoWindowState.BeforeDestroy(m_hWndWindow);")
close = init.index("::SendMessageW(m_hWndWindow, WM_CLOSE, 0, 0);")
create = init.index("| m_VideoWindowState.CreateStyle(m_bExclusiveScreen),")
assert save < close < init.index("CreateWindowExW(") < create
print("Video window recreation contract passed")
