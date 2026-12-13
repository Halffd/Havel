      // Drain every pending event before the connection goes away. Disconnecting
      // with events still queued is a protocol error in its own right, and the
      // roundtrip is what guarantees the compositor has processed the last
      // commit (and therefore sent any releases we are about to depend on).
      wl_display_roundtrip(display);
    // Detach the listener BEFORE destroying the proxy. libwayland fires the
    // release event for a wl_buffer from its own dispatch; with the listener
    // still attached, that callback runs against freed user data and the
    // client then issues a request on a destroyed proxy, which the compositor
    // reports as "invalid object N".
      wl_buffer_set_user_data(buffer->handle, nullptr);
    // xdg_wm_base's ping/pong protocol exists since version 1, but binding it
    // at version 1 makes the compositor enforce the version-1 event set with
    // no way to negotiate higher, and wl_registry_bind with a version HIGHER
    // than advertised is a protocol error. Bind each interface at the version
    // this client was implemented against, capped by what the compositor offers.
    // userData is nullptr whenever destroyBuffer() detached the listener, which
    // is the only case where the buffer is being torn down. Dereferencing it
    // unconditionally is a null-pointer crash, so bail out here.
    if (!userData)
      return;
  // Un-attach before destroying any buffer. The compositor only sends a
  // buffer's release event once no surface references it, so destroying a
  // still-attached wl_buffer makes the in-flight release land on a proxy the
  // client already destroyed - "wl_display#1: error 0: invalid object N".
  // Committing a null attach plus a roundtrip makes the compositor drop its
  // reference first, so the releases are guaranteed to have arrived.
  if (wlSurface && !buffers.empty()) {
    wl_surface_attach(wlSurface, nullptr, 0, 0);
    wl_surface_commit(wlSurface);
    if (owner && owner->display)
      wl_display_roundtrip(owner->display);
  }
    Impl::destroyBuffer(buffer.get());