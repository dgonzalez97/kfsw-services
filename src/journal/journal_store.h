#ifndef KFSW_JOURNAL_STORE_H
#define KFSW_JOURNAL_STORE_H

#include <kfsw/services/journal.h>

#define KFSW_JOURNAL_PATH "/kfsw/journal.bin"
#define KFSW_JOURNAL_HEADER_SIZE 16U
#define KFSW_JOURNAL_RECORD_SIZE 72U

#define KFSW_JOURNAL_TOTAL_CAPACITY                                                                \
	(CONFIG_KFSW_JOURNAL_CAPACITY + 2 + CONFIG_KFSW_JOURNAL_EVIDENCE_DEPTH)

struct kfsw_journal_store {
	uint64_t sequences[KFSW_JOURNAL_TOTAL_CAPACITY];
	uint8_t classes[KFSW_JOURNAL_TOTAL_CAPACITY];
	uint64_t replacement_sequence;
	uint8_t replacement_class;
	uint32_t overwritten;
	uint32_t protected_overwritten;
	uint64_t next_sequence;
	uint64_t highest_boot;
	uint16_t held;
	uint32_t corrupt;
	bool ready;
};

int kfsw_journal_store_open(struct kfsw_journal_store *store);
int kfsw_journal_store_append(struct kfsw_journal_store *store, struct kfsw_journal_record *record);
int kfsw_journal_store_get(struct kfsw_journal_store *store, uint16_t age,
			   struct kfsw_journal_record *record);
int kfsw_journal_store_get_after(struct kfsw_journal_store *store, uint64_t sequence,
				 struct kfsw_journal_record *record);

#endif
