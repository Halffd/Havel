@tree src
@include/*
@CMakeLists.txt
@src/media/Audio*
# Fully Suport ALSA api
With ifdef too

# Support PipeWire native API

Stop using the PulseAudio layer
PulseAudio never gets a proper sink-input.

Use PipeWire nodes directly:

find node by application.name

read/write param Props.Volume

commit update

PipeWire allows full per-stream control, AND Proton apps show up there.

You want this class:

pw_node
pw_properties
pw_proxy
pw_stream

ensure all volume, set output/input and other functions use the detected backend
