#pragma once

// A composition layer over the game window's client area that shows the status until the game's frames do, since frames can cover the child window.
namespace Layer
{
	// Makes the layer's devices before the game makes its own, then sets Status::layerPrepared, also when there is none.
	void Prepare();

	// Shows a_bgra (top-down premultiplied BGRA, a_size) at a_at in a_game's client area, false when there is no layer.
	bool Show(HWND a_game, const std::vector<std::uint32_t>& a_bgra, SIZE a_size, POINT a_at);

	// Takes the layer off the window and releases it. A later Show makes it again.
	void Close();
}
