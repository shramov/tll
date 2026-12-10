tll-logic-control
=================

:Manual Section: 7
:Manual Group: TLL
:Subtitle: Control and service export logic

Synopsis
--------

.. code-block:: yaml

    tll.proto: control
    service: <string>
    service-tags: <list>
    hostname: <string>
    config: <path>
    async-config-dump: <bool>

Defined in module ``tll-logic-control``

Description
-----------

Control logic exposes processor state and limited modifications through input channels and,
optionally, through an uplink. It can report channel states and configuration, change log levels or
can ask the processor to forward a message (for a full list of commands see `Data messages`_). When
a resolve channel is configured, it also registers the service and exports channels marked for
resolution. Usually it is configured in a separate ``control`` worker so handling commands does not
incur latency spikes on data workers.

Communication scheme is defined in ``yaml://tll/logic/control.yaml``, resolve messages use
``yaml://tll/logic/resolve.yaml``.

Channels
~~~~~~~~

``processor`` - required; exactly one processor control channel, usually ``ipc://;master=processor/ipc``

``input`` - optional list of channels for control clients. Connect and disconnect notifications on
these channels are used to track client addresses. Data messages from the processor are forwarded
to connected clients and to an active uplink.

``uplink`` - optional; at most one channel. When it becomes active, control sends a ``Hello``
message and requests a processor state dump. Control messages received on the uplink are handled
like messages from input channels. Configuration dumps requested over the uplink are asynchronous
by default and are paced according to the uplink's ``WriteFull`` and ``WriteReady`` notifications.

``resolve`` - optional; at most one channel. On activation, control registers service metadata and
requests a processor state dump. Active channels configured for export are then published through
this channel.

Init parameters
~~~~~~~~~~~~~~~

``service=<string>`` (default empty) - service name advertised to the uplink and resolve channel.
Required when ``resolve`` is configured.

``service-tags=<list>`` (default empty) - comma separated list of tags advertised with the service.
YAML config variant ``control.service-tags: [a, b, c]`` is also accepted.

``hostname=<string>`` (default detected from the system) - hostname advertised in ``Hello`` and
resolve service and channel exports. If empty, the system hostname and, when available, domain name
are used.

``config=<path>`` (default empty) - optional YAML file used to persist mutconfig values set with
``ConfigSet``. An existing file is loaded when the channel opens. Updates are written to a temporary
file and renamed into place.

``async-config-dump=<bool>`` (default ``true``) - queue ``ConfigGet`` requests received over the
uplink and send their replies incrementally. This parameter does not affect requests received on
input channels.

Resolve export
~~~~~~~~~~~~~~

Channels are exported only when a ``resolve`` channel is configured and ``tll.resolve.export=yes``
init parameter is set. Export name defaults to the channel name and can be overriden with
``tll.resolve.export-name=<string>`` parameter.

Each time channel enters ``Active`` state client init and open parameters are sent to resolve server.
Client parameters are taken from the channel's ``client`` config subtree. Child channel parameters
under ``client.children`` are exported recursively, with child names appended to the parent export
name using ``/``. Values under ``client.replace.host`` are replaced with the configured or detected
hostname.

Mutable config
~~~~~~~~~~~~~~

Processor configuration is readonly and can not be modified after it is loaded but every channel has
its own config subtree linked into root config under ``sys.<channel-name>``. Control logic has
``info.config`` that can be modified by commands from ``input`` or ``uplink`` channels. This subtree
can be linked

Data messages
~~~~~~~~~~~~~

The following data messages are accepted on ``input`` and ``uplink``:

``ConfigGet`` - contains a configuration path to browse. Sends each matching ``ConfigValue``
followed by ``ConfigEnd``.

``ConfigSet`` - updates the control logic's mutable configuration with the supplied key/value
pairs. If ``config`` is set, the updated values are persisted to that file. Replies with ``Ok`` or
``Error``.

``StateDump`` - sends the cached ``StateUpdate`` messages followed by ``StateDumpEnd``. The cache
is populated from processor state notifications and removes channels when their state is
``Destroy``.

``MessageForward`` - asks the processor to send a message to the named destination channel. The
message type, scheme message name, sequence number, address, and JSON-encoded body are specified in
the request. An empty body creates a zero-initialized message. Replies with ``Ok`` or ``Error``.

``SetLogLevel`` - sets the logging level for a logger prefix, optionally recursively. Replies with
``Ok`` or ``Error``.

``ChannelClose`` - asks the processor to close a named channel. Replies with ``Ok`` or ``Error``;
an unknown channel produces ``Error``.

``Ping`` - replies with ``Pong``.

Uplink
~~~~~~

When an uplink becomes active, control sends ``Hello`` with the control scheme version, service,
hostname, and tags. State notifications received from the processor are forwarded to input clients
and the active uplink; ``StateDumpEnd`` is forwarded as well. A newly active processor, uplink, or
resolve channel triggers a request for a fresh processor state dump.

Examples
--------

Register a service and export active channels to resolve server located at localhost:

.. code-block:: yaml

  processor.module:
    - module: tll-logic-control

  processor.objects:
    control:
      worker: control
      init:
        tll.proto: control
        service: example
        service-tags: web,internal
        hostname: node1
      channels: {processor: control-processor, resolve: control-resolve}
    control-processor:
      worker: control
      init: ipc://;mode=client;master=processor/ipc;scheme=channel://processor
      depends: control
    control-resolve:
      worker: control
      init: tcp://::1:5555;mode=client
      depends: control

    api:
      init: tcp://*:8080;mode=server;tll.resolve.export=yes;scheme=yaml://some/data/scheme.yaml

Listen on local Unix socket ``control.sock`` for control messages and use mutable config as open
parameters for data channel (without persistent config it is empty by default and ``data`` channel
will try to reopen until ``data-host`` variable is set from outside):

.. code-block:: yaml

  processor.module:
    - module: tll-logic-control

  processor.objects:
    control:
      worker: control
      init: control://;service=socket-example
      channels: {processor: control-processor, input: control-local}
    control-processor:
      worker: control
      init: ipc://;mode=client;master=processor/ipc;scheme=channel://processor
      depends: control
    control-local:
      worker: control
      init: tcp://./control.sock;mode=server
      depends: control

    data:
      init: tcp://;mode=client
      open.host: !link /sys/control/info/config/data-host

See also
--------

``tll-channel-resolve(7)``, ``tll-logic-common(7)``
