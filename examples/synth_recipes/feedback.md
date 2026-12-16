# Feedback voices

Run `./build/ylc --base . -i synth_recipes/feedback.ylc` from the repository root.
Enter `demo () |> play_pattern 0.;` or play one voice at a time.

## Vault

```ocaml
vault 48. 1.6 |> play_node;
```

For *Medium*, Emptyset sent sine and noise pulses into Woodchester Mansion
and improvised with microphone returns from an adjacent booth.
[DMY interview](https://dmy.co/features/emptyset-interview-the-house-posed-obscure-questions)

On *Recur*, they combined an Abbey Road plate with springs, other plates,
amps and a live room. Changing mic placement and routing changed where
the system started to sustain itself.
[Fact interview](https://www.factmag.com/2013/11/30/unexpected-artefacts-pushing-the-envelope-with-bristols-emptyset/)

Vault strikes two damped delays with a falling sine and a noise burst.
The longer path also hears the shorter one and inverts its return.
Change the delay times to resize the space independently of the strike.

## Shear

```ocaml
shear 55. 6. |> play_node;
```

Much of *Dissever* started with a fixed chord of 10–15 sines. The duo
played the mixer, moving microphones around amps and pushing a flanger
against preamp saturation and bus compression.
[CDM interview](https://cdm.link/emptyset-interview-dissever/)

Shear holds ten sines. Two slow oscillators move the delay and return gain
at different rates. Lower the feedback modulation from 0.23 to 0.03 to
keep the return below unity and hear more of the beating chord.

## Ballast

```ocaml
ballast 36.71 2.6 |> play_node;
```

For *DOOM*, Mick Gordon split one sine across two pedal paths, a tape
echo and spring path, and a miked amp path. He mixed, EQ'd and compressed
the returns. Repeated passes produced rhythmic changes.
[GDC talk report](https://www.thumbsticks.com/mick-gordon-crafted-doom-soundtrack/)

Ballast pulses one sine through fuzz, wavefolding, a long feedback delay
and a short inverted loop with a cabinet-like bandpass. The compressor
reacts to their sum. Change the trigger rate to shift the pulse against
the echoes.

All three use synthetic delays. The tunings and gain settings are original.
