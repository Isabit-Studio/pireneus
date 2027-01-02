# Physics and play mode

## Physics (`src/physics`)

Two engines simulate the scene. Both are built as static libraries from their sources:

- [Box3D](https://github.com/erincatto/box3d) (v0.1.0, still alpha) for 3D objects;
- [Box2D](https://github.com/erincatto/box2d) (v3.2.0) for 2D objects, in the XY plane.

```c
PhysicsWorld* world = physics_create(&scene, &project.settings);
physics_set_body(world, object, &def);         // an object's body : its component's, or a script's
physics_step(world, 1.0f / rate);              // at a fixed rate
physics_update_scene(world, alpha);            // interpolated transforms, written back to the scene
physics_destroy(world);
```

[Scripts](Scripting#physics-enginephysics) have all of it through `engine->physics`: bodies, forces, velocities, casts,
contacts.

- **Bodies**: one per object that has a **Rigid Body** component (static, kinematic, dynamic), or that a script gives
  one to.
- **Triggers**: bodies that stop nothing, and tell scripts what goes in and out of them.
- **Collider**: chosen per object (box, sphere or circle, capsule, convex hull, triangles). In
  automatic mode, it comes from the model, the editable mesh or the sprite:
  - a static editable mesh gets an exact collider (its triangles);
  - a dynamic one gets its convex hull.
- **[Terrains](Terrain)**: always static, one triangle mesh per chunk, made again when it's sculpted. Planets pull the dynamic
  bodies around them in place of the world's gravity: `physics_gravity_at()`.
  Their [vegetation](Terrain#vegetation) can collide too: a trunk or a hull per plant, chosen by type.
- **Cooked geometry**: hulls and triangle meshes come from `asset_get_collision()`. The editor cooks them
  (`editor/authoring/physics/collision_cook.c`); a game's pack already has them. A hull has 44 vertices at most: Box3D
  numbers its half-edges on 8 bits.
- **Density, friction, restitution**: the object's physics material's, or its own without one.
- **Layers**: collisions are filtered by the project's layers and their matrix.

### Character controller

It's a [script](Scripting#the-character-controller), built into the engine
(`src/script/builtin/character_controller.c`): to be used as it is, or copied into a project and changed.

The character is a real dynamic body, a capsule with locked rotation, not a kinematic shape moved by
hand. It falls, gets pushed by what hits it, pushes what it walks into according to their masses, and
rides moving platforms.

- **Ground**: zero friction, and the ground is detected with a shape cast.
- **Walking** applies impulses with a bounded change of velocity.
- **Slopes**: gravity is cancelled on walkable slopes, so the character doesn't slide.
- **Standing on objects**: the character pushes back on the dynamic objects it stands on.
- **Jumping**: a cooldown separates two jumps.
- **Planets**: up is against the gravity where it stands (`gravity_at()`): it walks all around a [planet](Terrain#planets).

## Play mode (editor)

- **Starting**: **Ctrl+P** or the Play button. `editor_play()` copies the scene and starts
  `scene_runtime_start`.
- **While playing**: Pause and Step are available, and the menu bar is tinted.
- **Scripts**: playing waits for the project's [scripts](Scripting#in-the-editor) to be compiled.
- **Controls**: click in the view to give the game the keyboard and the mouse; Escape takes them back.
- **Changing scenes**: a script may load others. Stopping comes back to the one being edited.
- **Stopping**: Stop (`editor_stop()`) restores the copy, so nothing that moved in game stays in the
  scene.
- **Same as the game**: `editor/app/play_mode.cpp` only starts, feeds and stops `scene_runtime`, which
  [standalone games](Standalone-Games) run too.
- **Tool materials**: `tool_nodraw` and `tool_clip` are invisible in game, but keep their collision.
