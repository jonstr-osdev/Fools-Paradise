/*************************************************************************************//*
/
/ JON-STR 03-13-2026
/  - IC (Intermediate Code) linked list -- doubly-linked with sentinel head
/  - ic_add, ic_init, ic_push/ic_pop for nested compilation contexts
/
*//*************************************************************************************/

#include "lang/lang.h"
#include "stdlib/stdlib.h"
#include "stdlib/string.h"

/* ==== ic_init -- reset IC list to empty (sentinel points to itself) ==== */

void ic_init(compiler_ctx_t *cc)
{
    /* free any existing nodes */
    ic_node_t *n = cc->ic_head.next;
    while (n != &cc->ic_head)
    {
        ic_node_t *next = n->next;
        free(n);
        n = next;
    }
    cc->ic_head.next = &cc->ic_head;
    cc->ic_head.prev = &cc->ic_head;
    cc->ic_head.ic_code = IC_END;
}

/* ==== ic_add -- append new IC node to tail of list ==== */

void ic_add(compiler_ctx_t *cc, u16 opcode, i64 data, hash_class_t *cls)
{
    ic_node_t *node = (ic_node_t *)malloc(sizeof(ic_node_t));
    if (!node)
    {
        return;
    }
    memset(node, 0, sizeof(ic_node_t));
    node->ic_code  = opcode;
    node->ic_data  = data;
    node->ic_class = cls;
    node->ic_line  = (cc->include_stk == (0)) ? cc->line_num : 0;

    /* insert before sentinel (= append to tail) */
    ic_node_t *tail = cc->ic_head.prev;
    node->prev = tail;
    node->next = &cc->ic_head;
    tail->next = node;
    cc->ic_head.prev = node;
}

/* ==== ic_push -- save current IC context for nested compilation ==== */

void ic_push(compiler_ctx_t *cc)
{
    ic_ctx_stk_t *frame = (ic_ctx_stk_t *)malloc(sizeof(ic_ctx_stk_t));
    if (!frame)
    {
        return;
    }
    frame->next = cc->ic_stk;
    frame->head = cc->ic_head;

    /* fix up the saved sentinel's neighbors to point to the saved copy */
    if (frame->head.next != &cc->ic_head)
    {
        frame->head.next->prev = &frame->head;
        frame->head.prev->next = &frame->head;
    }
    else
    {
        frame->head.next = &frame->head;
        frame->head.prev = &frame->head;
    }

    cc->ic_stk = frame;

    /* reinit a fresh IC list */
    cc->ic_head.next = &cc->ic_head;
    cc->ic_head.prev = &cc->ic_head;
}

/* ==== ic_pop -- restore saved IC context ==== */

void ic_pop(compiler_ctx_t *cc)
{
    /* free current IC list */
    ic_node_t *n = cc->ic_head.next;
    while (n != &cc->ic_head)
    {
        ic_node_t *next = n->next;
        free(n);
        n = next;
    }

    ic_ctx_stk_t *frame = cc->ic_stk;
    if (!frame)
    {
        cc->ic_head.next = &cc->ic_head;
        cc->ic_head.prev = &cc->ic_head;
        return;
    }

    cc->ic_stk = frame->next;
    cc->ic_head = frame->head;

    /* fix up restored sentinel's neighbors */
    if (cc->ic_head.next != &frame->head)
    {
        cc->ic_head.next->prev = &cc->ic_head;
        cc->ic_head.prev->next = &cc->ic_head;
    }
    else
    {
        cc->ic_head.next = &cc->ic_head;
        cc->ic_head.prev = &cc->ic_head;
    }

    free(frame);
}
