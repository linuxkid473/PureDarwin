/*
 * Copyright (c) 2026 The PureDarwin Project.
 *
 * This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at https://mozilla.org/MPL/2.0/.
 */

#import <Foundation/NSRangeEntries.h>
#import <Foundation/NSString.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    NSRange range;
    void *value;
} NSRangeEntry;

struct NSRangeEntries {
    NSRangeEntry *entries;
    NSUInteger count;
    NSUInteger capacity;
    BOOL ownsObjects;
};

static void retainValue(NSRangeEntries *self, void *value) {
    if (self->ownsObjects) {
        [(id)value retain];
    }
}

static void releaseValue(NSRangeEntries *self, void *value) {
    if (self->ownsObjects) {
        [(id)value release];
    } else {
        free(value);
    }
}

static NSRangeEntries *createEntries(NSUInteger capacity, BOOL ownsObjects) {
    NSRangeEntries *self = calloc(1, sizeof(NSRangeEntries));

    self->capacity = (capacity < 4) ? 4 : capacity;
    self->entries = calloc(self->capacity, sizeof(NSRangeEntry));
    self->ownsObjects = ownsObjects;
    return self;
}

NSRangeEntries *NSCreateRangeToCopiedObjectEntries(NSUInteger capacity) {
    return createEntries(capacity, YES);
}

NSRangeEntries *NSCreateRangeToOwnedPointerEntries(NSUInteger capacity) {
    return createEntries(capacity, NO);
}

void NSResetRangeEntries(NSRangeEntries *self) {
    for (NSUInteger i = 0; i < self->count; i++) {
        releaseValue(self, self->entries[i].value);
    }
    self->count = 0;
}

void NSFreeRangeEntries(NSRangeEntries *self) {
    NSResetRangeEntries(self);
    free(self->entries);
    free(self);
}

NSUInteger NSCountRangeEntries(NSRangeEntries *self) {
    return self->count;
}

static void makeRoom(NSRangeEntries *self, NSUInteger at) {
    if (self->count + 1 > self->capacity) {
        self->capacity *= 2;
        self->entries = realloc(self->entries, self->capacity * sizeof(NSRangeEntry));
    }
    memmove(&self->entries[at + 1], &self->entries[at],
            (self->count - at) * sizeof(NSRangeEntry));
    self->count++;
}

static void removeEntry(NSRangeEntries *self, NSUInteger at) {
    releaseValue(self, self->entries[at].value);
    memmove(&self->entries[at], &self->entries[at + 1],
            (self->count - at - 1) * sizeof(NSRangeEntry));
    self->count--;
}

/* The first entry that ends after index, count when there is none. The entries are sorted and do not overlap. */
static NSUInteger firstEndingAfter(NSRangeEntries *self, NSUInteger index) {
    NSUInteger low = 0, high = self->count;

    while (low < high) {
        NSUInteger middle = low + (high - low) / 2;

        if (NSMaxRange(self->entries[middle].range) > index) {
            high = middle;
        } else {
            low = middle + 1;
        }
    }
    return low;
}

/* Joins entry at with the one before it when they touch and hold equal objects. Text typed a character at a time
 * would otherwise be a run per character. Owned pointers are never shared, so never equal. */
static void joinWithPrevious(NSRangeEntries *self, NSUInteger at) {
    if (!self->ownsObjects || at == 0 || at >= self->count) {
        return;
    }

    NSRangeEntry *before = &self->entries[at - 1], *entry = &self->entries[at];

    if (NSMaxRange(before->range) == entry->range.location &&
        (before->value == entry->value || [(id)before->value isEqual:(id)entry->value])) {
        before->range.length += entry->range.length;
        removeEntry(self, at);
    }
}

void NSRangeEntryDelete(NSRangeEntries *self, NSUInteger index) {
    NSUInteger at = firstEndingAfter(self, index);

    if (at < self->count && NSLocationInRange(index, self->entries[at].range)) {
        removeEntry(self, at);
    }
}

/* The entry covering range.location; range.length only matters to callers
 * that then check the effective range against it. */
void *NSRangeEntryAtRange(NSRangeEntries *self, NSRange range) {
    return NSRangeEntryAtIndex(self, range.location, NULL);
}

void NSRangeEntriesRemoveEntryAtIndex(NSRangeEntries *self, NSUInteger index) {
    NSRangeEntryDelete(self, index);
}

NSRangeEnumerator NSRangeEntryEnumerator(NSRangeEntries *self) {
    return NSExplodeRangeEntries(self);
}

void NSRangeEntryInsert(NSRangeEntries *self, NSRange range, void *value) {
    if (range.length == 0) {
        return;
    }
    NSRangeEntriesDivideAndConquer(self, range);

    NSUInteger at = firstEndingAfter(self, range.location);

    makeRoom(self, at);
    self->entries[at].range = range;
    self->entries[at].value = value;
    retainValue(self, value);
    joinWithPrevious(self, at + 1);
    joinWithPrevious(self, at);
}

void *NSRangeEntryAtIndex(NSRangeEntries *self, NSUInteger index, NSRange *effectiveRange) {
    NSUInteger at = firstEndingAfter(self, index);

    if (at < self->count && NSLocationInRange(index, self->entries[at].range)) {
        if (effectiveRange != NULL) {
            *effectiveRange = self->entries[at].range;
        }
        return self->entries[at].value;
    }
    if (effectiveRange != NULL) {
        *effectiveRange = NSMakeRange(NSNotFound, 0);
    }
    return NULL;
}

void NSRangeEntriesDivideAndConquer(NSRangeEntries *self, NSRange range) {
    NSUInteger end = NSMaxRange(range);

    for (NSUInteger i = firstEndingAfter(self, range.location);
         i < self->count && self->entries[i].range.location < end; ) {
        NSRange existing = self->entries[i].range;
        NSUInteger existingEnd = NSMaxRange(existing);

        BOOL keepHead = existing.location < range.location;
        BOOL keepTail = existingEnd > end;

        if (keepHead && keepTail) {
            void *value = self->entries[i].value;

            self->entries[i].range = NSMakeRange(existing.location,
                                                 range.location - existing.location);
            makeRoom(self, i + 1);
            self->entries[i + 1].range = NSMakeRange(end, existingEnd - end);
            self->entries[i + 1].value = value;
            retainValue(self, value);
            return;
        } else if (keepHead) {
            self->entries[i].range = NSMakeRange(existing.location,
                                                 range.location - existing.location);
            i++;
        } else if (keepTail) {
            self->entries[i].range = NSMakeRange(end, existingEnd - end);
            i++;
        } else {
            removeEntry(self, i);
        }
    }
}

void NSRangeEntriesExpandAndWipe(NSRangeEntries *self, NSRange range, NSInteger delta) {
    NSRangeEntriesDivideAndConquer(self, range);

    NSUInteger from = NSMaxRange(range);
    for (NSUInteger i = 0; i < self->count; i++) {
        if (self->entries[i].range.location >= from) {
            self->entries[i].range.location =
                (NSUInteger)((NSInteger)self->entries[i].range.location + delta);
        }
    }
    joinWithPrevious(self, firstEndingAfter(self, range.location));
}

/* Only meaningful on a DEBUG build; the callers leave it in as a tripwire. */
void NSRangeEntriesVerify(NSRangeEntries *self, NSUInteger length) {
}

void NSRangeEntriesDump(NSRangeEntries *self) {
    for (NSUInteger i = 0; i < self->count; i++) {
        NSLog(@"  {%lu, %lu} -> %p",
              (unsigned long)self->entries[i].range.location,
              (unsigned long)self->entries[i].range.length,
              self->entries[i].value);
    }
}

NSRangeEnumerator NSExplodeRangeEntries(NSRangeEntries *self) {
    NSRangeEnumerator enumerator = { self, 0 };

    return enumerator;
}

BOOL NSNextRangeEnumeratorEntry(NSRangeEnumerator *enumerator, NSRange *range, void **value) {
    NSRangeEntries *self = enumerator->entries;

    if (enumerator->index >= self->count) {
        return NO;
    }
    if (range != NULL) {
        *range = self->entries[enumerator->index].range;
    }
    if (value != NULL) {
        *value = self->entries[enumerator->index].value;
    }
    enumerator->index++;
    return YES;
}
