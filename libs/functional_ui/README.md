# Functional UI prototype

The YLC side is split into a generic backend and a model-specific script:

```text
Model + Msg -> update -> Model -> view -> Widget tree
```

`Ui.ylc` owns the pure model, messages, update function, and view data.
`ImGui.ylc` owns only the C bindings and generic widget helpers.
The example owns state arrays, callbacks, and its widget composition.

Audio parameter writes belong in a separate effect bridge after `update`.
