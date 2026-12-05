# Direct3D 9 state blocks

The runtime implements `IDirect3DStateBlock9` with the native semantics the
D3D9 debug runtime and a real `d3d9.dll` exhibit. The fixture tests in
`tests/fixture/d3d9_frame.c` cover them; the opt-in
`native_d3d9_stateblock_oracle` compares the same cases against the system
D3D9 device.

## Custom blocks (CreateStateBlock)

`CreateStateBlock(D3DSBT_ALL/PIXELSTATE/VERTEXSTATE)` takes one snapshot of
the state named by its type. The type is retained for the block's lifetime.
`Capture` refreshes the values of the states already in the block and never
adds states outside its type.

- `ALL`: render states, texture-stage and sampler states, textures, vertex
  streams (buffer, offset, stride, frequency), index buffer, declaration or
  FVF, shaders, viewport, scissor, transforms, material, lights, clip planes
  and shader constants.
- `PIXEL`: pixel render states, texture-stage states, all sampler slots
  (including the four vertex samplers, as native D3D9 does), pixel shader and
  pixel constants.
- `VERTEX`: vertex render states, the shared texture-stage states, the four
  vertex samplers, lights, FVF or declaration, vertex shader and vertex
  constants, and each stream's frequency divider. The stream buffer, offset,
  stride, index buffer, transforms, material, clip planes, viewport and
  scissor are not vertex state.

Native `Capture` does not retain a new stream byte offset. CreateStateBlock's
initial snapshot does capture it; a later `Capture` refreshes the buffer,
stride and frequency but keeps the stored offset.

A predefined block keeps the lights it had when it was created. `Capture`
updates those lights; lights created later do not join the block.

## Recorded blocks (BeginStateBlock/EndStateBlock)

Recording stores the successful state-setting calls made between Begin and
End. It does not change the live device: getters inside the recording, and
after End, still see the old state. Every assignment is stored, including one
that writes the value already present, and the last assignment to the same
state wins (the D3D9 documentation does not guarantee call order).

The recorded block holds a mask per state plus the recorded value, so Apply
changes only what was named. `SetLight` and `LightEnable` are separate
fields: each restores only its own field. Applying a recording that only set
a light leaves the light's enabled flag alone, and the reverse.

`CreateStateBlock`, `Apply` and `Capture` are rejected while a recording is
active. Calls that are not recordable (draws, clears, presentation, resource
creation, render-target changes, ...) execute normally.

`Capture` on a recorded block refreshes the values of the states already in
its mask and keeps the mask; it does not turn the block into an all-state
block.

## Lifetime, references and Reset

A state block holds COM references to its device and to the resources in its
snapshot. Releasing the block drops them. Destroying a device drops an
unfinished recording and the bindings it holds. On `RunProcess` teardown,
COM drops these bindings before forcibly retiring leaked interface objects.
A recaptured block can own a resource published after the block, so guest
address order does not imply a safe destruction order.

Native D3D9 requires every user-created state block to be released before
`Reset`, and refuses the call while any exists (or while recording). The
runtime tracks that count and returns `D3DERR_INVALIDCALL` in the same case.
A successful Reset clears the whole device state, including transforms,
material, lights, clip planes, shader constants, FVF and the vertex
processing flag, not only the render states.

The runtime does not yet enforce native D3D9's separate precondition that
every user `D3DPOOL_DEFAULT` resource is released before Reset; that needs a
device-wide default-pool inventory and is outside the state-block change.

## Native comparison

The oracle is Windows-only because it creates a real D3D9 device; the hosted
CI machines are headless. It is opt-in:

```sh
cmake -S . -B out/native-d3d9 -DRECOMP_NATIVE_D3D9_TESTS=ON
cmake --build out/native-d3d9 --target native_d3d9_stateblock_oracle
ctest --test-dir out/native-d3d9 -R native_d3d9
```

It checks deferred recording, equal-value and set-and-undo recording,
recorded Capture masks, custom Capture masks, light inventory and separate
light fields, stream Capture/Apply, shader/sampler restoration and the Reset
precondition.
