/* SPDX-License-Identifier: GPL-2.0 */
#ifndef _ASM_LKL_TASK_STACK_H
#define _ASM_LKL_TASK_STACK_H

struct lkl_task_stack;

/*
 * The stack a new host thread runs its Linux code on (kernel/task_stack.c).
 * May sleep.  0 with *stack NULL when the host runs threads on its own stacks.
 */
int lkl_task_stack_get(struct lkl_task_stack **stack);
/* A stack no thread runs on.  Any context; NULL is fine. */
void lkl_task_stack_put(struct lkl_task_stack *stack);
/* A task is gone and its stack is about to be: give back what is kept too many.  Any context. */
void lkl_task_stack_trim(void);

#endif
