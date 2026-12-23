# lifecycle-field-bindings plugin

Field-binding plugin for the S-CORE Lifecycle module. It observes the Launch Manager through `ILmControl`
(`register_run_target_activation_callback()` for push, `get_active_run_target()` for the start-up pull) and never
calls `activate_run_target()`.

## Settings

| Setting | Meaning |
|---|---|
| `mw_com_config` | Path of the mw::com service instance manifest (required, use an absolute path). |
| `instance_specifier` | Default `StateManager/LaunchManager/Instance`. |
| `vel.resource_id` | Identity of the node (required; set by `--resource-id`). |
| `vel.input_queue_depth` | Default 256. |

The plugin supplies `message_id`, `source_id`, `resource_id`, `timestamp_ns` and `run_target`; `ILmControl` exposes no
per-process state. A raw record that does not satisfy the configured raw schema is dropped with a `SCHEMA_VIOLATION`
diagnostic (error 1005), so the schema in use must require only fields the plugin supplies.

## Run against a real Launch Manager

`<lifecycle>` is a checkout of `https://github.com/eclipse-score/lifecycle`.

1. **Build and stage the Launch Manager** (in `<lifecycle>`). The demo configuration
   `examples/demo_verification/lifecycle_demo_test.json` sets `bin_dir` to `/tmp/tests/examples`; remove components
   that cannot be built on the host from its `components` and the `Running` run target first.
   ```
   bazel build //score/launch_manager:launch_manager //examples/control_application:lmcontrol //examples/control_application:control_daemon //examples/cpp_alive_supervised_app //examples/cpp_lifecycle_app //examples/c_supervised_app //examples/demo_verification:examples_lm_config
   L=$PWD; D=/tmp/tests/examples; sudo mkdir -p $D/etc
   sudo cp $L/bazel-bin/score/launch_manager/src/daemon/launch_manager $L/bazel-bin/examples/control_application/{lmcontrol,control_daemon} \
     $L/bazel-bin/examples/cpp_alive_supervised_app/cpp_alive_supervised_app $L/bazel-bin/examples/cpp_lifecycle_app/cpp_lifecycle_app \
     $L/bazel-bin/examples/c_supervised_app/c_supervised_app $D/
   sudo cp $L/bazel-bin/examples/demo_verification/etc/lifecycle_demo_test.bin $L/tests/utils/environments/mw_com_config.json \
     $L/examples/demo_verification/logging.json $D/etc/
   ```
   The `ActivationResult` event of the Launch Manager instance must allow two subscribers (`maxSubscribers: 2`):
   `control_daemon` takes one, the plugin the other. The manifest above allows it; with 1, the plugin fails with
   "Subscriber count exceeded".

2. **Start the Launch Manager** (root; it starts in the `Startup` run target):
   ```
   sudo rm -f /dev/shm/lola-*
   cd /tmp/tests/examples && sudo ./launch_manager -c etc/lifecycle_demo_test.bin
   ```

3. **Build and stage the collector and plugin** (in this repository):
   ```
   bazel build //src/collector:vel_collector_bin
   bazel build --config=x86_64-linux //src/plugins/lifecycle-field-bindings:liblifecycle-field-bindings.so
   mkdir -p ~/vel_run/plugins && cp -f bazel-bin/src/plugins/lifecycle-field-bindings/liblifecycle-field-bindings.so ~/vel_run/plugins/
   ```
   The collector needs a manifest for the same service: `/tmp/tests/examples/etc/mw_com_config.json`, or
   `examples/mw_com_config.json` of this folder (the upstream documentation manifest with `maxSubscribers` 2).

4. **Start the collector** (root, because the Launch Manager's shared memory is root-owned; it may start before or
   after the Launch Manager):
   ```
   sudo bazel-bin/src/collector/vel_collector_bin --config $PWD/interfaces/score-evidence-layer-package/collectors/lifecycle-collector.yaml --plugin-dir ~/vel_run --resource-id node-1 --setting mw_com_config=/tmp/tests/examples/etc/mw_com_config.json --wait-secs 60
   ```
   Expected log: `stage="PLUGIN" event=source_connected`, then `stage="SOURCE"` and `stage="EMIT"`.

5. **Change the run target:** `cd /tmp/tests/examples && sudo ./lmcontrol Running`. The collector logs the activation
   as one `stage="EMIT"` record, or a `SCHEMA_VIOLATION` if the record is dropped. Return with
   `sudo ./lmcontrol Startup`.

## Notes

- Exit code 2 means the source was not available within `--wait-secs`: check the manifest path and that the Launch
  Manager runs as root.
- "No logging configuration files could be found" is harmless; logging falls back to the console.
- The binaries need the glibc and libstdc++ of the lifecycle toolchain. On an older host, build and run everything
  (Launch Manager and collector share memory) in the lifecycle devcontainer.
