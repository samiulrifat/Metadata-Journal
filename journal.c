#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <stdint.h>

#define JOURNAL_MAGIC 0x4A524E4C
#define FS_MAGIC 0x56534653
#define REC_DATA 1
#define REC_COMMIT 2
#define BLOCK_SIZE 4096
#define NAME_LEN 28
#define JOURNAL_SIZE (16 * BLOCK_SIZE)

FILE *disk_image;

struct superblock {
  uint32_t magic;
  uint32_t block_size;
  uint32_t total_blocks;
  uint32_t inode_count;

  uint32_t journal_block;
  uint32_t inode_bitmap;
  uint32_t data_bitmap;
  uint32_t inode_start;
  uint32_t data_start;

  uint8_t _pad[128 - 9*4];
};

struct inode {
  uint16_t type;
  uint16_t links;
  uint32_t size;
  uint32_t direct[8];
  uint32_t ctime;
  uint32_t mtime;
  uint8_t _pad[128 - (2+2+4 + 8*4 + 4 + 4)];
};

struct dirent {
  uint32_t inode;
  char name[NAME_LEN];
};

struct journal_header {
  uint32_t magic;
  uint32_t nbytes_used;
};

struct rec_header {
  uint16_t type;
  uint16_t size;
};

int cmd_create(const char *name);
int cmd_install();

int bitmap_get(uint8_t *bitmap, int pos) {
  int byte_idx = pos / 8;
  int bit_idx = pos % 8;
  return (bitmap[byte_idx] >> bit_idx) & 1;
}

void bitmap_set(uint8_t *bitmap, int pos) {
  int byte_idx = pos / 8;
  int bit_idx = pos % 8;
  bitmap[byte_idx] |= (1 << bit_idx);
}

void bitmap_clear(uint8_t *bitmap, int pos) {
  int byte_idx = pos / 8;
  int bit_idx = pos % 8;
  bitmap[byte_idx] &= ~(1 << bit_idx);
}

int bitmap_find_free(uint8_t *bitmap, int size) {
  for (int i = 0; i < size; i++) {
    if (!bitmap_get(bitmap, i)) {
      return i;
    }
  }
  return -1;
}

void read_block(uint32_t block_no, uint8_t *buf) {
  fseek(disk_image, block_no * BLOCK_SIZE, SEEK_SET);
  fread(buf, 1, BLOCK_SIZE, disk_image);
}

void write_block(uint32_t block_no, uint8_t *buf) {
  fseek(disk_image, block_no * BLOCK_SIZE, SEEK_SET);
  fwrite(buf, 1, BLOCK_SIZE, disk_image);
}

struct superblock *read_superblock() {
  static struct superblock sb;
  fseek(disk_image, 0, SEEK_SET);
  fread(&sb, sizeof(sb), 1, disk_image);
  return &sb;
}

void init_journal_if_needed() {
  struct journal_header hdr;

  fseek(disk_image, BLOCK_SIZE, SEEK_SET);
  fread(&hdr, sizeof(hdr), 1, disk_image);

  if (hdr.magic != JOURNAL_MAGIC) {
    memset(&hdr, 0, sizeof(hdr));
    hdr.magic = JOURNAL_MAGIC;
    hdr.nbytes_used = sizeof(struct journal_header);
    
    fseek(disk_image, BLOCK_SIZE, SEEK_SET);
    fwrite(&hdr, sizeof(hdr), 1, disk_image);
    fflush(disk_image);
  }
}

void read_journal_header(struct journal_header *hdr) {
  fseek(disk_image, BLOCK_SIZE, SEEK_SET);
  fread(hdr, sizeof(*hdr), 1, disk_image);
}

void write_journal_header(struct journal_header *hdr) {
  fseek(disk_image, BLOCK_SIZE, SEEK_SET);
  fwrite(hdr, sizeof(*hdr), 1, disk_image);
  fflush(disk_image);
}

void read_journal(uint8_t *buf) {
  fseek(disk_image, BLOCK_SIZE, SEEK_SET);
  fread(buf, 1, JOURNAL_SIZE, disk_image);
}

void write_journal(uint8_t *buf) {
  fseek(disk_image, BLOCK_SIZE, SEEK_SET);
  fwrite(buf, 1, JOURNAL_SIZE, disk_image);
  fflush(disk_image);
}

int journal_append_data(uint8_t *journal, struct journal_header *hdr,
                        uint32_t block_no, uint8_t *data) {
  uint16_t record_size = sizeof(struct rec_header) + sizeof(block_no) + BLOCK_SIZE;

  if (hdr->nbytes_used + record_size > JOURNAL_SIZE) {
    return -1;
  }

  struct rec_header rec_hdr;
  rec_hdr.type = REC_DATA;
  rec_hdr.size = record_size;
  
  uint32_t offset = hdr->nbytes_used;
  memcpy(journal + offset, &rec_hdr, sizeof(rec_hdr));
  offset += sizeof(rec_hdr);

  memcpy(journal + offset, &block_no, sizeof(block_no));
  offset += sizeof(block_no);

  memcpy(journal + offset, data, BLOCK_SIZE);
  offset += BLOCK_SIZE;

  hdr->nbytes_used = offset;
  
  return 0;
}

int journal_append_commit(uint8_t *journal, struct journal_header *hdr) {
  uint16_t record_size = sizeof(struct rec_header);

  if (hdr->nbytes_used + record_size > JOURNAL_SIZE) {
    return -1;
  }

  struct rec_header rec_hdr;
  rec_hdr.type = REC_COMMIT;
  rec_hdr.size = record_size;
  
  uint32_t offset = hdr->nbytes_used;
  memcpy(journal + offset, &rec_hdr, sizeof(rec_hdr));

  hdr->nbytes_used += record_size;
  
  return 0;
}

int find_free_inode(struct superblock *sb) {
  uint8_t inode_bitmap[BLOCK_SIZE];

  read_block(sb->inode_bitmap, inode_bitmap);

  int inode_num = bitmap_find_free(inode_bitmap, sb->inode_count);
  
  return inode_num;
}

int find_free_dirent_slot(struct superblock *sb) {
  uint8_t root_dir_block[BLOCK_SIZE];

  read_block(sb->data_start, root_dir_block);
  
  struct dirent *dirents = (struct dirent *)root_dir_block;
  int slots_per_block = BLOCK_SIZE / sizeof(struct dirent);

  for (int i = 0; i < slots_per_block; i++) {
    if (dirents[i].inode == 0 && dirents[i].name[0] == '\0') {
      return i;
    }
  }
  
  return -1;
}

int cmd_create(const char *name) {
  struct superblock *sb = read_superblock();
  struct journal_header hdr;
  uint8_t journal_buf[JOURNAL_SIZE];

  init_journal_if_needed();

  read_journal_header(&hdr);
  read_journal(journal_buf);

  uint8_t inode_bitmap[BLOCK_SIZE];
  uint8_t root_dir_block[BLOCK_SIZE];
  uint8_t inode_table_block[BLOCK_SIZE];

  read_block(sb->inode_bitmap, inode_bitmap);

  uint32_t joff = sizeof(struct journal_header);
  while (joff + sizeof(struct rec_header) <= hdr.nbytes_used) {
    struct rec_header rh;
    memcpy(&rh, journal_buf + joff, sizeof(rh));
    if (rh.size == 0 || joff + rh.size > hdr.nbytes_used) break;
    if (rh.type == REC_DATA) {
      uint32_t block_no;
      memcpy(&block_no, journal_buf + joff + sizeof(rh), sizeof(block_no));
      uint8_t *data = journal_buf + joff + sizeof(rh) + sizeof(block_no);
      if (block_no == sb->inode_bitmap) {
        memcpy(inode_bitmap, data, BLOCK_SIZE);
      }
    }
    joff += rh.size;
  }

  int inode_num = bitmap_find_free(inode_bitmap, sb->inode_count);
  if (inode_num < 0) {
    fprintf(stderr, "No free inodes\n");
    return 1;
  }

  read_block(sb->data_start, root_dir_block);
  uint32_t inode_table_block_no = sb->inode_start + (inode_num / (BLOCK_SIZE / sizeof(struct inode)));
  read_block(inode_table_block_no, inode_table_block);

  joff = sizeof(struct journal_header);
  while (joff + sizeof(struct rec_header) <= hdr.nbytes_used) {
    struct rec_header rh;
    memcpy(&rh, journal_buf + joff, sizeof(rh));
    if (rh.size == 0 || joff + rh.size > hdr.nbytes_used) break;
    if (rh.type == REC_DATA) {
      uint32_t block_no;
      memcpy(&block_no, journal_buf + joff + sizeof(rh), sizeof(block_no));
      uint8_t *data = journal_buf + joff + sizeof(rh) + sizeof(block_no);
      if (block_no == inode_table_block_no) {
        memcpy(inode_table_block, data, BLOCK_SIZE);
      } else if (block_no == sb->data_start) {
        memcpy(root_dir_block, data, BLOCK_SIZE);
      }
    }
    joff += rh.size;
  }

  struct dirent *dirents = (struct dirent *)root_dir_block;
  int slots_per_block = BLOCK_SIZE / sizeof(struct dirent);
  int dirent_slot = -1;
  for (int i = 0; i < slots_per_block; i++) {
    if (dirents[i].inode == 0 && dirents[i].name[0] == '\0') { dirent_slot = i; break; }
  }
  if (dirent_slot < 0) {
    fprintf(stderr, "No free directory entries\n");
    return 1;
  }

  bitmap_set(inode_bitmap, inode_num);

  struct inode *inodes = (struct inode *)inode_table_block;
  int inode_idx = inode_num % (BLOCK_SIZE / sizeof(struct inode));
  inodes[inode_idx].type = 1;  // file
  inodes[inode_idx].links = 1;
  inodes[inode_idx].size = 0;
  inodes[inode_idx].ctime = time(NULL);
  inodes[inode_idx].mtime = time(NULL);
  memset(inodes[inode_idx].direct, 0, sizeof(inodes[inode_idx].direct));

  dirents[dirent_slot].inode = inode_num;
  strncpy(dirents[dirent_slot].name, name, NAME_LEN - 1);
  dirents[dirent_slot].name[NAME_LEN - 1] = '\0';
  uint8_t root_inode_block[BLOCK_SIZE];
  if (inode_table_block_no == sb->inode_start) {
    struct inode *tbl_inodes = (struct inode *)inode_table_block;
    tbl_inodes[0].size += sizeof(struct dirent);
  } else {
    read_block(sb->inode_start, root_inode_block);
    struct inode *root_inodes = (struct inode *)root_inode_block;
    root_inodes[0].size += sizeof(struct dirent);
  }

  uint16_t data_record_size = sizeof(struct rec_header) + sizeof(uint32_t) + BLOCK_SIZE;
  uint16_t commit_record_size = sizeof(struct rec_header);
  int extra = (inode_table_block_no == sb->inode_start) ? 0 : 1;
  uint16_t total_needed = (3 + extra) * data_record_size + commit_record_size;
  
  if (hdr.nbytes_used + total_needed > JOURNAL_SIZE) {
    fprintf(stderr, "Journal full. Run install first.\n");
    return 1;
  }

  if (journal_append_data(journal_buf, &hdr, sb->inode_bitmap, inode_bitmap) < 0) {
    fprintf(stderr, "Failed to append inode bitmap to journal\n");
    return 1;
  }
  
  if (journal_append_data(journal_buf, &hdr, inode_table_block_no, inode_table_block) < 0) {
    fprintf(stderr, "Failed to append inode table to journal\n");
    return 1;
  }

  if (inode_table_block_no != sb->inode_start) {
    if (journal_append_data(journal_buf, &hdr, sb->inode_start, root_inode_block) < 0) {
      fprintf(stderr, "Failed to append root inode block to journal\n");
      return 1;
    }
  }
  
  if (journal_append_data(journal_buf, &hdr, sb->data_start, root_dir_block) < 0) {
    fprintf(stderr, "Failed to append root directory to journal\n");
    return 1;
  }

  if (journal_append_commit(journal_buf, &hdr) < 0) {
    fprintf(stderr, "Failed to append COMMIT\n");
    return 1;
  }

  write_journal(journal_buf);
  write_journal_header(&hdr);
  
  printf("Successfully created file '%s' (logged in journal, not yet installed)\n", name);
  return 0;
}

struct transaction {
  uint32_t start_offset;
  uint32_t end_offset;
  struct rec_header commit_hdr;
};

int parse_journal(uint8_t *journal, struct journal_header *hdr,
                  struct transaction *txns, int max_txns) {
  int txn_count = 0;
  uint32_t offset = sizeof(struct journal_header);
  
  while (offset < hdr->nbytes_used && txn_count < max_txns) {
  uint32_t txn_start = offset;
  int32_t last_commit_offset = -1;

    while (offset < hdr->nbytes_used) {
      struct rec_header rec_hdr;
      if (offset + sizeof(rec_hdr) > hdr->nbytes_used) {
        return -1;
      }
      memcpy(&rec_hdr, journal + offset, sizeof(rec_hdr));
      if (rec_hdr.size == 0) return -1;
      
      if (rec_hdr.type == REC_DATA) {
        offset += rec_hdr.size;
      } else if (rec_hdr.type == REC_COMMIT) {
        last_commit_offset = offset;
        offset += rec_hdr.size;
        break;
      } else {
        fprintf(stderr, "Unknown record type: %u\n", rec_hdr.type);
        return -1;
      }
    }

    if (last_commit_offset != -1) {
      txns[txn_count].start_offset = txn_start;
      txns[txn_count].end_offset = last_commit_offset;
      txn_count++;
    }
  }
  
  return txn_count;
}

int cmd_install() {
  struct superblock *sb = read_superblock();
  struct journal_header hdr;
  uint8_t journal_buf[JOURNAL_SIZE];

  read_journal_header(&hdr);
  read_journal(journal_buf);

  if (hdr.magic != JOURNAL_MAGIC) {
    fprintf(stderr, "Journal not initialized\n");
    return 1;
  }

  struct transaction txns[100];
  int txn_count = parse_journal(journal_buf, &hdr, txns, 100);
  
  if (txn_count < 0) {
    fprintf(stderr, "Error parsing journal\n");
    return 1;
  }
  
  if (txn_count == 0) {
    printf("No committed transactions to install\n");
    return 0;
  }

  for (int t = 0; t < txn_count; t++) {
    uint32_t offset = txns[t].start_offset;
    uint32_t end_offset = txns[t].end_offset;

    while (offset < end_offset) {
      struct rec_header rec_hdr;
      memcpy(&rec_hdr, journal_buf + offset, sizeof(rec_hdr));
      
      if (rec_hdr.type == REC_DATA) {
        uint32_t block_no;
        memcpy(&block_no, journal_buf + offset + sizeof(rec_hdr), sizeof(block_no));

        uint8_t *data = journal_buf + offset + sizeof(rec_hdr) + sizeof(block_no);

        write_block(block_no, data);
        
        offset += rec_hdr.size;
      } else {
        offset += rec_hdr.size;
      }
    }
  }

  memset(journal_buf, 0, JOURNAL_SIZE);
  write_journal(journal_buf);

  hdr.nbytes_used = sizeof(struct journal_header);
  write_journal_header(&hdr);
  
  printf("Successfully installed %d transaction(s). Journal cleared.\n", txn_count);
  return 0;
}

void cleanup() {
  if (disk_image) {
    fclose(disk_image);
  }
}

int main(int argc, char *argv[]) {
  if (argc < 2) {
    fprintf(stderr, "Usage: %s create <name> | install\n", argv[0]);
    return 1;
  }

  disk_image = fopen("vsfs.img", "r+b");
  if (!disk_image) {
    perror("Error opening vsfs.img");
    return 1;
  }

  int result = 1;
  if (strcmp(argv[1], "create") == 0) {
    if (argc < 3) {
      fprintf(stderr, "Usage: %s create <name>\n", argv[0]);
      cleanup();
      return 1;
    }
    result = cmd_create(argv[2]);
  } else if (strcmp(argv[1], "install") == 0) {
    result = cmd_install();
  } else {
    fprintf(stderr, "Unknown command: %s\n", argv[1]);
    result = 1;
  }

  cleanup();
  return result;
}



