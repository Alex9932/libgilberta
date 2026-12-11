#include "module.h"
#if TESTMODULE_FILETRANSFER

#include <libgilberta.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include "input.h"

#define FT_SPEED_UPDATE_INTERVAL 500
#define FT_PROGRESS_WIDTH 24

#define MAX_CONNECTIONS 32

#define CON_STATE_DISCONNECTED 0b00000000
#define CON_STATE_READY        0b00000001
#define CON_STATE_F_SEND       0b00000010
#define CON_STATE_F_RECV       0b00000100
#define CON_STATE_PENDING      0b10000000

typedef struct ConTransfer {
	FILE* file;
	char  path[128];
	uint64_t size;
	uint64_t transferred;
	uint8_t  buffer[1024];
	size_t   pending_len;
	uint64_t start_time;
	uint64_t last_time;
	uint64_t last_transferred;
	double   speed;
} ConTransfer;

typedef struct ConState {
	glbconn_t* con;
	uint32_t state;
	uint32_t _padding;
	ConTransfer send;
	ConTransfer recv;
} ConState;

#define CON_COMMAND_NOP        0x00
#define CON_COMMAND_ACK        0x01
#define CON_COMMAND_SEND       0x02
#define CON_COMMAND_END        0x03

// client -> SEND -> server (ch = 0)
// client <- ACK  <- server (ch = 0) 
// client -> DATA -> server (ch = 1)
// client -> END  -> server (ch = 0)

typedef struct ConCommand {
	uint32_t command;
	uint32_t length;
	uint64_t file_size;
	char     payload[128];
} ConCommand;

static uint8_t     is_client   = 0;
static uint8_t     is_ipv6     = 0;
static const char* address     = NULL;

static glballoc_t  allocator   = {0};
static glblog_t    logger      = {0};
static glbchan_t   channels[2] = {0};

static char        command[INPUT_BUFFER_LENGTH];

static ConState    connections[MAX_CONNECTIONS] = { 0 };

// The same code as in timer.c
#ifdef GILBERTA_WINDOWS
#include <windows.h>
static LARGE_INTEGER freq = { 0 };
static uint64_t timer_get_current_ms() {
	if (freq.QuadPart == 0) { QueryPerformanceFrequency(&freq); }
	LARGE_INTEGER now;
	QueryPerformanceCounter(&now);
	return (uint64_t)((now.QuadPart * 1000) / freq.QuadPart);
}
#else
#include <time.h>
static uint64_t timer_get_current_ms() {
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (uint64_t)(ts.tv_sec * 1000 + ts.tv_nsec / 1000000) + 1; // +1 to avoid 0 timestamp (0 means "not started")
}
#endif

static void log_callback(GLBLogLevel level, const char* message) {
	const char* level_str = "";
	switch (level) {
	case GLB_LOG_INFO:  level_str = "**"; break;
	case GLB_LOG_WARN:  level_str = "!!"; break;
	case GLB_LOG_ERROR: level_str = "@@"; break;
	case GLB_LOG_DEBUG: level_str = "DD"; break;
	}
	printf("%s %s\n", level_str, message);
}

static int ProcessArgs(int argc, char** argv) {
	for (int i = 1; i < argc; i++) {
		if (strcmp(argv[i], "-6") == 0) {
			is_ipv6 = 1;
		}
		else if (strcmp(argv[i], "-c") == 0) {
			if (i + 1 >= argc) { return 1; }
			is_client = 1;
			address = argv[++i];
		}
		else {
			return 1;
		}
	}

	return 0;
}

static void FTFormatSize(uint64_t bytes, char* buffer, size_t size) {
	const char* units[] = { "B", "KiB", "MiB", "GiB" };

	double value = (double)bytes;
	int unit = 0;

	while (value >= 1024.0 && unit < 3) {
		value /= 1024.0;
		unit++;
	}

	snprintf(buffer, size, "%.2f %s", value, units[unit]);
}

static void FTPrintProgress(const char* direction, const ConState* constate, const ConTransfer* transfer) {

	uint64_t now = timer_get_current_ms();
	uint64_t elapsed = now - transfer->last_time;

	//if (elapsed < FT_SPEED_UPDATE_INTERVAL) {
	//	return;
	//}

	double progress = transfer->size ? (double)transfer->transferred / (double)transfer->size : 1.0;

	if (progress > 1.0) {
		progress = 1.0;
	}

	int filled = (int)(progress * (FT_PROGRESS_WIDTH + 1));

	char transferred[32];
	char total[32];
	char speed[32];

	FTFormatSize(transfer->transferred, transferred, sizeof(transferred));
	FTFormatSize(transfer->size, total, sizeof(total));
	FTFormatSize((uint64_t)transfer->speed, speed, sizeof(speed));

	glbconinfo_t info = { 0 };
	glb_getconinfo(constate->con, &info);

	uint64_t eta = 0;

	if (transfer->speed > 0.0 && transfer->transferred < transfer->size) {
		eta = (uint64_t)((transfer->size - transfer->transferred) / transfer->speed);
	}

	printf("\r%-8s [", direction);

	for (int i = 0; i < FT_PROGRESS_WIDTH; i++) {
		putchar(i < filled ? '#' : '-');
	}

	printf("] %5.1f%%  %s / %s  %s/s  ETA %02llu:%02llu  RTT %u ms, Retransmissions: %u  ",
		progress * 100.0,
		transferred,
		total,
		speed,
		(unsigned long long)(eta / 60),
		(unsigned long long)(eta % 60),
		info.rtt,
		info.retransmit_count);

	fflush(stdout);
}

static void FTPrintCompleted(const ConTransfer* transfer) {
	uint64_t elapsed = timer_get_current_ms() - transfer->start_time;

	double average_speed = elapsed ? (double)transfer->transferred * 1000.0 / (double)elapsed : 0.0;

	char size[32];
	char speed[32];

	FTFormatSize(transfer->transferred, size, sizeof(size));
	FTFormatSize((uint64_t)average_speed, speed, sizeof(speed));

	printf("\nCompleted: %s transferred in %llu seconds (%s/s)\n", size, (unsigned long long)(elapsed / 1000), speed);
}

static void FTInitTransferStats(ConTransfer* transfer) {
	uint64_t now = timer_get_current_ms();

	transfer->start_time = now;
	transfer->last_time = now;
	transfer->last_transferred = transfer->transferred;
	transfer->speed = 0.0;
}

static void FTUpdateTransferStats(ConTransfer* transfer) {
	uint64_t now = timer_get_current_ms();
	uint64_t elapsed = now - transfer->last_time;

	if (elapsed < FT_SPEED_UPDATE_INTERVAL) {
		return;
	}

	uint64_t delta = transfer->transferred - transfer->last_transferred;

	transfer->speed = (double)delta * 1000.0 / (double)elapsed;

	transfer->last_time = now;
	transfer->last_transferred = transfer->transferred;
}

static int FTGetFileSize(FILE* file, uint64_t* size) {
#ifdef _WIN32
	if (_fseeki64(file, 0, SEEK_END) != 0) {
		return 0;
	}

	int64_t result = _ftelli64(file);

	if (result < 0 || _fseeki64(file, 0, SEEK_SET) != 0) {
		return 0;
	}
#else
	if (fseeko(file, 0, SEEK_END) != 0) {
		return 0;
	}

	int64_t result = (int64_t)ftello(file);

	if (result < 0 || fseeko(file, 0, SEEK_SET) != 0) {
		return 0;
	}
#endif

	*size = (uint64_t)result;
	return 1;
}

static char* SkipSpaces(char* str) {
	while (*str && isspace((unsigned char)*str)) {
		str++;
	}
	return str;
}

static void TrimTrailingSpaces(char* str) {
	size_t len = strlen(str);

	while (len > 0 && isspace((unsigned char)str[len - 1])) {
		str[--len] = '\0';
	}
}

static int ParsePath(char* path) {
	path = SkipSpaces(path);
	TrimTrailingSpaces(path);

	if (*path == '\0') {
		return 0;
	}

	if (*path == '"') {
		char* end = strrchr(path + 1, '"');
		if (!end) {
			return 0;
		}

		*end = '\0';

		if (*(SkipSpaces(end + 1)) != '\0') {
			return 0;
		}

		memmove(path, path + 1, strlen(path));
	}

	return (*path != '\0');
}

static int CheckFile(const char* path) {
	FILE* file = fopen(path, "rb");
	if (!file) { return 0; }
	fclose(file);
	return 1;
}

static void PrintConnectionInfo(glbconn_t* connection) {
	if (!connection) { return; }
	char buffer[256];
	glbconinfo_t coninfo = { 0 };
	glb_getconinfo(connection, &coninfo);
	snprintf(buffer, 256, "Peer - %s:%u", coninfo.inet_addr, coninfo.inet_port);
	log_callback(GLB_LOG_INFO, buffer);
}

static ConState* FindConnection(glbconn_t* con) {
	for (uint32_t i = 0; i < MAX_CONNECTIONS; i++) {
		if (connections[i].con == con) {
			return &connections[i];
		}
	}

	return NULL;
}

static void ProcessCommand(const char* cmd, glbctx_t* ctx) {
	//log_callback(GLB_LOG_ERROR, cmd); // Just echo command

	char buffer[INPUT_BUFFER_LENGTH];

	strncpy(buffer, cmd, sizeof(buffer) - 1);
	buffer[sizeof(buffer) - 1] = '\0';

	char* cursor = SkipSpaces(buffer);
	TrimTrailingSpaces(cursor);

	if (*cursor == '\0') {
		return;
	}

	/* Extract command name */
	char* args = cursor;

	while (*args && !isspace((unsigned char)*args)) {
		args++;
	}

	if (*args) {
		*args++ = '\0';
		args = SkipSpaces(args);
	}

	if (strcmp(cursor, "help") == 0) {
		log_callback(GLB_LOG_INFO, "----------- HELP -----------");
		log_callback(GLB_LOG_INFO, " help                 - show this message");
		log_callback(GLB_LOG_INFO, " info                 - show local information");
		log_callback(GLB_LOG_INFO, " peers                - show active connections (server)");
		log_callback(GLB_LOG_INFO, " send <path>          - send file to server (client)");
		log_callback(GLB_LOG_INFO, " send <peer> <path>   - send file to client (server)");
		log_callback(GLB_LOG_INFO, " exit                 - close program");
		log_callback(GLB_LOG_INFO, "----------------------------");
		return;
	}

	if (strcmp(cursor, "info") == 0) {
		log_callback(GLB_LOG_INFO, "----------- INFO -----------");

		if (is_client) {
			log_callback(GLB_LOG_INFO, "Mode: Client");
			if (connections[0].con) {
				PrintConnectionInfo(connections[0].con);
			}
			else {
				log_callback(GLB_LOG_WARN, "Not connected");
			}
		}
		else {
			uint32_t count = 0;

			log_callback(GLB_LOG_INFO, "Mode: Server");

			for (uint32_t i = 0; i < MAX_CONNECTIONS; i++) {
				if (connections[i].con) {
					count++;
				}
			}

			snprintf(buffer, sizeof(buffer), "Active connections: %u / %u", count, MAX_CONNECTIONS);

			log_callback(GLB_LOG_INFO, buffer);
		}

		log_callback(GLB_LOG_INFO, "----------------------------");
		return;
	}

	if (strcmp(cursor, "peers") == 0) {
		if (is_client) {
			log_callback(GLB_LOG_WARN, "This command is available on server only");
			return;
		}

		log_callback(GLB_LOG_INFO, "----------- PEERS -----------");

		uint32_t count = 0;

		for (uint32_t i = 0; i < MAX_CONNECTIONS; i++) {
			if (connections[i].con) {
				snprintf(buffer, sizeof(buffer), "Peer %u:", i);
				log_callback(GLB_LOG_INFO, buffer);

				PrintConnectionInfo(connections[i].con);
				count++;
			}
		}

		if (count == 0) {
			log_callback(GLB_LOG_INFO, "No active connections");
		}

		log_callback(GLB_LOG_INFO, "-----------------------------");

		return;
	}

	if (strcmp(cursor, "send") == 0) {
		ConState* destination = NULL;
		char* path = args;

		if (is_client) {
			/* Client syntax: send <path> */
			destination = &connections[0];

			if (!destination->con) {
				log_callback(GLB_LOG_ERROR, "Not connected to server");
				return;
			}
		}
		else {
			/* Server syntax: send <peer id> <path> */
			char* end = NULL;
			unsigned long peer_id = strtoul(args, &end, 10);

			if (end == args || peer_id >= MAX_CONNECTIONS ||
				!isspace((unsigned char)*end)) {
				log_callback(GLB_LOG_ERROR,
					"Usage: send <peer id> <path>");
				return;
			}

			path = SkipSpaces(end);

			destination = &connections[peer_id];

			if (!destination->con) {
				log_callback(GLB_LOG_ERROR, "Peer not found");
				return;
			}
		}

		if (!ParsePath(path)) {
			log_callback(GLB_LOG_ERROR, "Invalid file path");
			return;
		}

		if (!CheckFile(path)) {
			log_callback(GLB_LOG_ERROR, "Cannot open file");
			return;
		}

		log_callback(GLB_LOG_INFO, path);

		if (strlen(path) >= sizeof(destination->send.path)) {
			log_callback(GLB_LOG_ERROR, "File path is too long");
			return;
		}

		/* Extract filename from path */
		char* filename = strrchr(path, '/');
		char* filename_win = strrchr(path, '\\');

		if (!filename || (filename_win && filename_win > filename)) {
			filename = filename_win;
		}

		filename = filename ? filename + 1 : path;

		if (*filename == '\0' ||
			strcmp(filename, ".") == 0 ||
			strcmp(filename, "..") == 0 ||
			strlen(filename) >= sizeof(destination->recv.path)) {
			log_callback(GLB_LOG_ERROR, "Invalid filename");
			return;
		}

		if (destination->state & (CON_STATE_F_SEND | CON_STATE_PENDING)) {
			log_callback(GLB_LOG_WARN, "Outgoing transfer already active");
			return;
		}

		if (destination->send.file) {
			log_callback(GLB_LOG_WARN, "Outgoing file is already open");
			return;
		}

		FILE* file = fopen(path, "rb");
		if (!file) {
			log_callback(GLB_LOG_ERROR, "Cannot open file");
			return;
		}

		uint64_t file_size = 0;
		if (!FTGetFileSize(file, &file_size)) {
			fclose(file);
			log_callback(GLB_LOG_ERROR, "Cannot determine file size");
			return;
		}

		// Send logic
		ConCommand cmd = { 0 };
		cmd.command = CON_COMMAND_SEND;
		cmd.length = (uint32_t)strlen(filename);
		cmd.file_size = file_size;
		memcpy(cmd.payload, filename, cmd.length + 1);

		glbsendinfo_t info = { 0 };
		info.channel_id = 0;
		info.con = destination->con;
		info.data = &cmd;
		info.len = sizeof(cmd);
		if (glb_send(ctx, &info) != GLB_SUCCESS) {
			log_callback(GLB_LOG_ERROR, "Cannot send file");
			fclose(file);
			return;
		}

		destination->send.file = file;
		destination->send.size = file_size;
		destination->send.transferred = 0;
		destination->send.pending_len = 0;
		FTInitTransferStats(&destination->send);

		snprintf(destination->send.path, 128, "%s", path);
		destination->state |= CON_STATE_PENDING;

		return;
	}

	log_callback(GLB_LOG_WARN, "Unknown command. Type 'help'.");
}

static int SendControlCommand(glbctx_t* ctx, glbconn_t* con, uint32_t command) {
	ConCommand cmd = { 0 };
	cmd.command = command;

	glbsendinfo_t info = { 0 };
	info.channel_id = 0;
	info.con = con;
	info.data = &cmd;
	info.len = sizeof(cmd);

	return glb_send(ctx, &info);
}

static void ProcessReceiveEvent(glbctx_t* ctx, glbevent_t* event) {
	glbconn_t* con = event->receive.connection;
	ConState* connection = FindConnection(con);
	if (!connection) {
		log_callback(GLB_LOG_WARN, "Received data from unknown connection");
		return;
	}

	switch (event->receive.channel) {
		case 0: {
			ConCommand cmd = { 0 };

			glbrecvinfo_t info = { 0 };
			info.con = con;
			info.channel_id = 0;
			info.buffer = &cmd;
			info.buflen = sizeof(cmd);

			int result = glb_popdata(ctx, &info);
			if (result != GLB_SUCCESS) {
				log_callback(GLB_LOG_ERROR, "Failed to pop control message");
				return;
			}

			if (info.datalen != sizeof(cmd)) {
				log_callback(GLB_LOG_WARN, "Invalid control message size");
				return;
			}

			switch (cmd.command) {
				case CON_COMMAND_SEND: {
					if (connection->state & CON_STATE_F_RECV) {
						log_callback(GLB_LOG_WARN, "Already receiving a file");
						break;
					}

					memcpy(connection->recv.path, cmd.payload, cmd.length + 1);
					connection->recv.file = fopen(connection->recv.path, "wb");

					if (!connection->recv.file) {
						log_callback(GLB_LOG_ERROR, "Cannot create destination file");
						log_callback(GLB_LOG_ERROR, connection->recv.path);
						break;
					}

					connection->recv.size = cmd.file_size;
					connection->recv.transferred = 0;
					connection->recv.pending_len = 0;

					FTInitTransferStats(&connection->recv);

					if (!connection->recv.file) {
						log_callback(GLB_LOG_ERROR, "Cannot create destination file");
						log_callback(GLB_LOG_ERROR, connection->recv.path);
						break;
					}

					if (SendControlCommand(ctx, con, CON_COMMAND_ACK) != GLB_SUCCESS) {
						log_callback(GLB_LOG_ERROR, "Cannot send ACK");
						fclose(connection->recv.file);
						connection->recv.file = NULL;
						connection->recv.path[0] = '\0';
						break;
					}

					connection->state |= CON_STATE_F_RECV;

					if (connection->recv.size == 0) {
						fclose(connection->recv.file);
						connection->recv.file = NULL;
						connection->recv.path[0] = '\0';
						connection->state &= ~CON_STATE_F_RECV;

						log_callback(GLB_LOG_INFO, "Received empty file");
					}

					log_callback(GLB_LOG_INFO, "Incoming file accepted");

					break;
				}
				case CON_COMMAND_ACK: {
					if (!(connection->state & CON_STATE_PENDING) || !connection->send.file) {
						log_callback(GLB_LOG_WARN, "Unexpected ACK");
						break;
					}

					connection->state &= ~CON_STATE_PENDING;
					connection->state |= CON_STATE_F_SEND;

					log_callback(GLB_LOG_INFO, "Peer accepted file transfer");

					break;
				}
				case CON_COMMAND_END: {
					if (!(connection->state & CON_STATE_F_RECV)) {
						log_callback(GLB_LOG_WARN, "Unexpected END command");
						break;
					}

					if (connection->recv.file) {
						fclose(connection->recv.file);
						connection->recv.file = NULL;
					}

					connection->recv.path[0] = '\0';
					connection->state &= ~CON_STATE_F_RECV;
					FTPrintCompleted(&connection->recv);
					log_callback(GLB_LOG_INFO, "File transfer completed");

					break;
				}
				default: {
					log_callback(GLB_LOG_WARN, "Unknown control command");
					break;
				}
			}

			break;
		}
		case 1: {
			// File data.
			if (!(connection->state & CON_STATE_F_RECV) || !connection->recv.file) {
				log_callback(GLB_LOG_WARN, "Received file data without active transfer");
				break;
			}

			uint8_t buffer[1024];

			glbrecvinfo_t info = { 0 };
			info.con = con;
			info.channel_id = 1;
			info.buffer = buffer;
			info.buflen = sizeof(buffer);

			int result = glb_popdata(ctx, &info);
			if (result != GLB_SUCCESS) {
				log_callback(GLB_LOG_ERROR, "Failed to pop file data");
				return;
			}

			if (info.datalen == 0 || info.datalen > connection->recv.size - connection->recv.transferred) {
				log_callback(GLB_LOG_ERROR, "Invalid file data size");
				break;
			}

			size_t written = fwrite(buffer, 1, info.datalen, connection->recv.file);

			if (written != info.datalen) {
				log_callback(GLB_LOG_ERROR, "Failed to write received data");

				fclose(connection->recv.file);
				connection->recv.file = NULL;
				connection->recv.path[0] = '\0';
				connection->state &= ~CON_STATE_F_RECV;
			}

			connection->recv.transferred += written;

			if (connection->recv.transferred == connection->recv.size) {
				fclose(connection->recv.file);
				connection->recv.file = NULL;
				connection->recv.path[0] = '\0';
				connection->state &= ~CON_STATE_F_RECV;

				FTPrintCompleted(&connection->recv);
				log_callback(GLB_LOG_INFO, "File transfer completed");
			}

			break;
		}
		default: {
			log_callback(GLB_LOG_WARN, "Received data on unknown channel");
			break;
		}
	}

}

static void ProcessSend(glbctx_t* ctx) {
	for (uint32_t i = 0; i < MAX_CONNECTIONS; i++) {
		ConState* connection = &connections[i];
		ConTransfer* transfer = &connection->send;

		if (!(connection->state & CON_STATE_F_SEND) ||
			(connection->state & CON_STATE_PENDING)) {
			continue;
		}

		if (!transfer->file) {
			log_callback(GLB_LOG_ERROR, "Outgoing file is not open");
			connection->state &= ~CON_STATE_F_SEND;
			continue;
		}

		/* Read next block if there is no pending data */
		if (transfer->pending_len == 0) {
			uint64_t remaining = transfer->size - transfer->transferred;

			if (remaining == 0) {
				fclose(transfer->file);
				transfer->file = NULL;
				transfer->path[0] = '\0';
				connection->state &= ~CON_STATE_F_SEND;

				FTPrintCompleted(&connection->send);
				log_callback(GLB_LOG_INFO, "File transfer completed");
				continue;
			}

			size_t block_size = sizeof(transfer->buffer);

			if (remaining < block_size) {
				block_size = (size_t)remaining;
			}

			size_t read = fread(transfer->buffer, 1, block_size, transfer->file);

			if (read == 0) {
				log_callback(GLB_LOG_ERROR, "Failed to read file");

				fclose(transfer->file);
				transfer->file = NULL;
				transfer->path[0] = '\0';
				connection->state &= ~CON_STATE_F_SEND;
				continue;
			}

			transfer->pending_len = read;
		}

		/* Try to enqueue the pending block */
		glbsendinfo_t info = { 0 };
		info.channel_id = 1;
		info.con = connection->con;
		info.data = transfer->buffer;
		info.len = transfer->pending_len;

		int result = glb_send(ctx, &info);

		if (result == GLB_SUCCESS) {
			transfer->transferred += transfer->pending_len;
			transfer->pending_len = 0;
		}
		else if (result == GLB_ERROR_QUEUE_FULL) {
			/* Keep pending data and retry on next iteration */
			continue;
		}
		else {
			log_callback(GLB_LOG_ERROR, "Failed to send file data");

			fclose(transfer->file);
			transfer->file = NULL;
			transfer->path[0] = '\0';
			transfer->pending_len = 0;
			connection->state &= ~CON_STATE_F_SEND;
			continue;
		}

		/* Check transfer completion */
        if (transfer->transferred == transfer->size) {
            fclose(transfer->file);
            transfer->file = NULL;
            transfer->path[0] = '\0';
            connection->state &= ~CON_STATE_F_SEND;

			FTPrintCompleted(&connection->send);
            log_callback(GLB_LOG_INFO, "File transfer completed");
        }
	}

	// Update stats
	for (int i = 0; i < MAX_CONNECTIONS; i++) {
		ConState* connection = &connections[i];

		if (connection->state & CON_STATE_F_SEND) {
			FTUpdateTransferStats(&connection->send);
			FTPrintProgress("** Sending", connection, &connection->send);
		}

		if (connection->state & CON_STATE_F_RECV) {
			FTUpdateTransferStats(&connection->recv);
			FTPrintProgress("** Receiving", connection, &connection->recv);
		}
	}
}

static void LaunchClient() {
	log_callback(GLB_LOG_INFO, "Launching client");

	glbcfg_t config = { 0 };
	config.ip = address;
	config.port = 12345;
	config.flags = GLB_FLAG_NETWORK_V4;
	if (is_ipv6) {
		config.flags = GLB_FLAG_NETWORK_V6;
	}
	config.alloc = &allocator;
	config.log = &logger;
	config.channel_count = 2;
	config.channels = channels;

	// Make context
	glbctx_t* ctx = glb_create(&config);
	if (!ctx) {
		log_callback(GLB_LOG_ERROR, "Failed to create context!");
		return;
	}

	log_callback(GLB_LOG_INFO, "Connecting to the server...");
	int res = glb_connect(ctx);
	if (res != GLB_SUCCESS) {
		log_callback(GLB_LOG_ERROR, "Failed to connect to server!");
		goto exit;
	}

	mutex_init(&mutex);
	THREAD_HANDLE thread = create_input_thread();

	while (keep_running) {
		glb_tick(ctx);

		glbevent_t event;
		while (glb_pollevent(ctx, &event) == GLB_SUCCESS) {
			switch (event.type) {

				case GLB_EVENT_CONNECT: {
					// Connected to the server
					connections[0].con = event.connect.connection;
					connections[0].state = CON_STATE_READY;

					//glbconinfo_t coninfo = { 0 };
					//glb_getconinfo(connections[0], &coninfo);
					//char coninfo_str[256];
					//snprintf(coninfo_str, sizeof(coninfo_str), "Connection info: IP: %s, Port: %d, State: %d, Channels: %d",
					//	coninfo.inet_addr, coninfo.inet_port, coninfo.state, coninfo.channel_count);
					log_callback(GLB_LOG_INFO, "Connected!");
					//log_callback(GLB_LOG_INFO, coninfo_str);
					PrintConnectionInfo(connections[0].con);
					break;
				}

				case GLB_EVENT_DISCONNECT: {
					// Disconnected form the server
					log_callback(GLB_LOG_INFO, "Disconnected form server!");
					log_callback(GLB_LOG_INFO, glb_getstring(event.disconnect.reason));
					connections[0].con = NULL;
					connections[0].state = CON_STATE_DISCONNECTED;
					keep_running = 0;
					break;
				}

				case GLB_EVENT_RECEIVE: {
					ProcessReceiveEvent(ctx, &event);
					break;
				}

				default: { break; }
			}
		}

		int has_command = 0;
		mutex_lock(&mutex);
		if (got_input) {
			memcpy(command, input_buffer, INPUT_BUFFER_LENGTH);
			has_command = 1;
			got_input = 0;
		}
		mutex_unlock(&mutex);

		if (has_command) {
			ProcessCommand(command, ctx);
		}

		ProcessSend(ctx);

	}


	join_thread(thread);
	mutex_destroy(&mutex);

	log_callback(GLB_LOG_INFO, "Exiting client...");
	glb_close(connections[0].con);

exit:
	// Free context
	glb_destroy(ctx);
}

static int InsertConnection(glbconn_t* con) {
	for (uint32_t i = 0; i < MAX_CONNECTIONS; i++) {
		if (connections[i].con == NULL) {
			connections[i].con = con;
			connections[i].state = CON_STATE_READY;
			return (int)i;
		}
	}

	return -1;
}

static int RemoveConnection(glbconn_t* con) {
	for (uint32_t i = 0; i < MAX_CONNECTIONS; i++) {
		if (connections[i].con == con) {
			connections[i].con = NULL;
			connections[i].state = CON_STATE_DISCONNECTED;
			return (int)i;
		}
	}

	return -1;
}

static void LaunchServer() {
	log_callback(GLB_LOG_INFO, "Launching server");

	glbcfg_t config = { 0 };
	config.ip = NULL;
	config.port = 12345;
	config.flags = GLB_FLAG_BIND_PORT;
	if (is_ipv6) {
		config.flags |= GLB_FLAG_NETWORK_MIXED; // Allow v4 and v6 connections
	}
	config.alloc = &allocator;
	config.log = &logger;
	config.max_connections = MAX_CONNECTIONS;
	config.channel_count = 2;
	config.channels = channels;

	// Make context
	glbctx_t* ctx = glb_create(&config);
	if (!ctx) {
		log_callback(GLB_LOG_ERROR, "Failed to create context!");
		return;
	}

	mutex_init(&mutex);
	THREAD_HANDLE thread = create_input_thread();

	while (keep_running) {
		glb_tick(ctx);

		glbevent_t event;
		while (glb_pollevent(ctx, &event) == GLB_SUCCESS) {
			switch (event.type) {

				case GLB_EVENT_CONNECT: {
					// Client connection
					glbconn_t* connection = event.connect.connection;

					int peer_id = InsertConnection(connection);
					if (peer_id < 0) {
						log_callback(GLB_LOG_ERROR, "Connection list is full!");
					}

					//glbconinfo_t coninfo = { 0 };
					//glb_getconinfo(connection, &coninfo);
					char coninfo_str[256];
					snprintf(coninfo_str, sizeof(coninfo_str), "Peer %d connected", peer_id);
					//snprintf(coninfo_str, sizeof(coninfo_str), "Connection info: IP: %s, Port: %d, State: %d, Channels: %d",
					//	coninfo.inet_addr, coninfo.inet_port, coninfo.state, coninfo.channel_count);
					//log_callback(GLB_LOG_INFO, "Connected!");
					log_callback(GLB_LOG_INFO, coninfo_str);
					PrintConnectionInfo(connection);
					break;
				}

				case GLB_EVENT_DISCONNECT: {
					// Disconnected form the server
					glbconn_t* connection = event.disconnect.connection;

					int peer_id = RemoveConnection(connection);
					//log_callback(GLB_LOG_INFO, "Peer disconnected!");
					//log_callback(GLB_LOG_INFO, glb_getstring(event.disconnect.reason));

					char coninfo_str[256];
					if (peer_id >= 0) {
						snprintf(coninfo_str, sizeof(coninfo_str), "Peer %d disconnected: %s", peer_id, glb_getstring(event.disconnect.reason));
						log_callback(GLB_LOG_INFO, coninfo_str);
					}

					break;
				}

				case GLB_EVENT_RECEIVE: {
					ProcessReceiveEvent(ctx, &event);
					break;
				}

				default: { break; }
			}
		}

		int has_command = 0;
		mutex_lock(&mutex);
		if (got_input) {
			memcpy(command, input_buffer, INPUT_BUFFER_LENGTH);
			has_command = 1;
			got_input = 0;
		}
		mutex_unlock(&mutex);

		if (has_command) {
			ProcessCommand(command, ctx);
		}

		ProcessSend(ctx);
	}


	join_thread(thread);
	mutex_destroy(&mutex);

	// Free context
	log_callback(GLB_LOG_INFO, "Exiting server...");
	glb_destroy(ctx);
}

int ModuleMain(int argc, char** argv, Allocator * alloc) {

	log_callback(GLB_LOG_INFO, "Process args");
	if (ProcessArgs(argc, argv)) {
		log_callback(GLB_LOG_INFO, "Invalid args!");
		return 1;
	}

	log_callback(GLB_LOG_INFO, "Starting gilberta filetransfer...");

	// Setup common configuration for both client and server
	allocator.malloc = alloc->mallocptr;
	allocator.free = alloc->freeptr;
	logger.log_func = log_callback;

	channels[0].flags = GLB_CHANNEL_FLAG_RELIABLE_ORDERED;
	channels[0].priority = 0;
	channels[1].flags = GLB_CHANNEL_FLAG_RELIABLE_ORDERED;
	channels[1].priority = 0;

	if (is_client) {
		LaunchClient();
	}
	else {
		LaunchServer();
	}

	return 0;
}

#endif