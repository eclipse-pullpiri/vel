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
per-process state, `workload_id`, `execution_id` or `state`. A raw record that does not satisfy the configured raw
schema is dropped with a `SCHEMA_VIOLATION` diagnostic (error 1005), so the schema in use must require only fields the
plugin supplies. With a schema that also requires `workload_id`, `execution_id` or `state` (such as the default
`score-lifecycle-state`), every record is rejected.

`timestamp_ns` is the plugin observation time: `ILmControl` provides no event timestamp, so it is taken when the
activation callback or the start-up pull is handled, not when the activation occurred.

The Run Target that is already active at start-up is read with `get_active_run_target()`, because no activation event
announces it. If that call fails and no activation callback has supplied a Run Target yet, `Start()` fails with
`VEL_ERR_SOURCE_UNAVAILABLE` so the host can retry it.

## Selecting a matching schema

`ILmControl` provides only the active Run Target, so the plugin is a Run Target-only source. The default
`score-lifecycle-state` schema and its collector config require fields the plugin cannot supply. To use the plugin,
copy `lifecycle-collector.yaml`, point `inputSchemaRef` at a raw schema that requires only the supplied fields, and
set `additionalFields: reject` only if no other field is expected:

```yaml
kind: RawEvidenceSchema
metadata: {name: score-lifecycle-run-target, version: 1.0.0}
spec:
  owner: score
  encoding: json
  messageType: ScoreLifecycleState
  additionalFields: reject
  fields:
    - {name: message_id, path: $.message_id, type: string, required: true}
    - {name: source_id, path: $.source_id, type: string, required: true}
    - {name: resource_id, path: $.resource_id, type: string, required: true}
    - {name: timestamp_ns, path: $.timestamp_ns, type: uint64, required: true}
    - {name: run_target, path: $.details.run_target, type: string, required: true}
```

The normalization rule and output schema selected by the collector config must not require `workload_id`,
`execution_id` or `state` either. The default rule and `score-normalized-evidence` require them (as
`identity.workloadId`, `identity.executionInstanceId` and `identity.correlationId`), so a matching rule is needed before
Run Target records can be normalized. The remaining fields become available when the Lifecycle module exposes them to
external consumers; only this plugin changes then.

## Run against a real Launch Manager

`<lifecycle>` is a checkout of `https://github.com/eclipse-score/lifecycle`.

1. **Build and stage the Launch Manager** (in `<lifecycle>`). The demo configuration
   `examples/demo_verification/lifecycle_demo_test.json` sets `bin_dir` to `/tmp/tests/examples`. Use a minimal copy
   of it in `<lifecycle>`: components `control_daemon` and `cpp_alive_supervised_app` only, `Startup` depending on
   `control_daemon` and `Running` on both. Add it to the `demo_verification` `BUILD` file with `launch_manager_config`
   (for example as `minimal_lm_config`) and build that target instead of `examples_lm_config`.
   ```
   bazel build --config=x86_64-linux //score/launch_manager:launch_manager //examples/control_application:lmcontrol //examples/control_application:control_daemon //examples/cpp_alive_supervised_app //examples/demo_verification:minimal_lm_config
   L=$PWD; D=/tmp/tests/examples; sudo mkdir -p $D/etc
   sudo cp $L/bazel-bin/score/launch_manager/src/daemon/launch_manager $L/bazel-bin/examples/control_application/{lmcontrol,control_daemon} \
     $L/bazel-bin/examples/cpp_alive_supervised_app/cpp_alive_supervised_app $D/
   sudo cp $L/bazel-bin/examples/demo_verification/etc/lifecycle_demo_minimal.bin $L/tests/utils/environments/mw_com_config.json $D/etc/
   sudo cp $L/examples/demo_verification/logging_console.json $D/etc/logging.json
   ```
   `--config=x86_64-linux` selects the Lifecycle hermetic GCC toolchain. Without it Bazel uses the host compiler and
   fails with "absolute path inclusion(s) found".
   The `ActivationResult` event of the Launch Manager instance must allow two subscribers (`maxSubscribers: 2`):
   `control_daemon` takes one, the plugin the other. Set it in `$L/tests/utils/environments/mw_com_config.json`; with 1,
   the plugin fails with "Subscriber count exceeded". Every process needs a unique `applicationID` (or none, then the
   uid is used); a shared one makes the second subscriber drop the first one's method handlers, and
   `lmcontrol` then fails with "communication error".

2. **Start the Launch Manager** (root; it starts in the `Startup` run target):
   ```
   sudo rm -f /dev/shm/lola-*
   cd /tmp/tests/examples && sudo ./launch_manager -c etc/lifecycle_demo_minimal.bin
   ```

3. **Build and stage the collector and plugin** (in this repository):
   ```
   bazel build //src/collector:vel_collector_bin
   bazel build --config=x86_64-linux //src/plugins/lifecycle-field-bindings:liblifecycle-field-bindings.so
   mkdir -p ~/vel_run/plugins && cp -f bazel-bin/src/plugins/lifecycle-field-bindings/liblifecycle-field-bindings.so ~/vel_run/plugins/
   ```
   The collector needs its own minimal consumer manifest: `examples/mw_com_config.json` of this folder (consumer
   instance only, no provider settings, own `applicationID` 2000). Do not point it at the Launch Manager's manifest:
   both processes would then share one `applicationID`, which must be unique per process.

4. **Start the collector** (root, because the Launch Manager's shared memory is root-owned; it may start before or
   after the Launch Manager):
   ```
   sudo bazel-bin/src/collector/vel_collector_bin --config $PWD/interfaces/score-evidence-layer-package/collectors/lifecycle-collector.yaml --plugin-dir ~/vel_run --resource-id node-1 --setting mw_com_config=$PWD/src/plugins/lifecycle-field-bindings/examples/mw_com_config.json --wait-secs 60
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
