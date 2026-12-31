menuconfig KFSW_COMMAND
	bool "K-FSW command service"
	help
	  Enable the command registry. Commands are registered at build time and
	  called by name from the shell or by ID over CSP.

if KFSW_COMMAND

config KFSW_COMMAND_MAX_COMMANDS
	int "Maximum registered commands"
	range 4 64
	default 32
	help
	  Bounds the static registry, one pointer per command. Startup fails if
	  the composed definition sets exceed this count, so the default holds
	  every command K-FSW has.

config KFSW_COMMAND_ADMISSION_MS
	int "Command admission wait in milliseconds"
	range 1 900
	default 500
	help
	  How long an invocation waits for the current handler to finish before
	  returning BUSY without executing. This does not limit handler execution.
	  The maximum is below the minimum remote reply timeout of 1000 ms.

config KFSW_COMMAND_RETRY
	bool "Ticketed command retries"
	select CSPRNG_NEEDED
	help
	  Reserve bounded server tickets before executing a retryable command.
	  Legacy requests remain available. Requires usable entropy at runtime;
	  ticket allocation fails closed when random generation is unavailable.

config KFSW_COMMAND_RETRY_SLOTS
	int "Retained command tickets"
	depends on KFSW_COMMAND_RETRY
	range 2 32
	default 8

config KFSW_COMMAND_RETRY_WINDOW_MS
	int "Command ticket lifetime in milliseconds"
	depends on KFSW_COMMAND_RETRY
	range 1000 600000
	default 60000

menuconfig KFSW_COMMAND_CSP
	bool "Expose commands over CSP"
	depends on KFSW_CSP
	help
	  Serve command requests on a dedicated CSP port. Without this the
	  registry is reachable only from local callers such as the shell.

if KFSW_COMMAND_CSP

config KFSW_COMMAND_CSP_PORT
	int "CSP command port"
	range 1 CSP_PORT_MAX_BIND
	default 11
	help
	  Distinct from file transfer (9) and the parameter adapter (10, 12).

config KFSW_COMMAND_TIMEOUT_MS
	int "Command receive timeout in milliseconds"
	range 1000 120000
	default 3000
	help
	  How long a remote command waits for its reply.

config KFSW_COMMAND_SERVER_STACK_SIZE
	int "Command server thread stack size"
	range 1024 16384
	default 3072

config KFSW_COMMAND_SERVER_PRIORITY
	int "Command server thread priority"
	default 2

config KFSW_COMMAND_HEALTH_DEADLINE_MS
	int "Longest silence of the command server in milliseconds"
	depends on KFSW_HEALTH
	range 130000 3600000
	default 180000
	help
	  The command server is watched by health as "command". It reports
	  before it waits for a request, before the handler and before the
	  reply. A handler that never returns misses this deadline, and the
	  watchdog resets the node. Keep it above the longest legal wait:
	  120 s for the request (KFSW_COMMAND_TIMEOUT_MS at its maximum),
	  60 s for the reply over RDP, and one shared descriptor budget
	  (KFSW_PARAM_LIST_TIMEOUT_MS) for all remote entries in hk_define.
	  Allow for the configuration lock and storage latency as well.

endif # KFSW_COMMAND_CSP

endif # KFSW_COMMAND
