# Harts ask one another by posting

Harts run on parallel host threads (ADR-0003), and a hart's state is touched only by its own thread while a slice runs. So what one hart needs of another (a software interrupt, a remote fence, a start, giving up direct stores to a page that code is to be compiled from, leaving compiled code so that the cache can be discarded) it posts: a bit in a word of the other hart, and that hart's stop point moved to the present. The other hart acts on it itself, at its next instruction boundary. Where the poster must know that it has, it waits; and it waits only between instructions and outside compiled code, where it can act on what is posted to it in turn.

The alternatives were to stop every hart for each such thing, which costs all of them for what concerns two, and to let a hart change another's state under a lock, which puts a lock around state that the interpreter's loop and compiled code read on every instruction.

## Consequences

Nothing on the path of an instruction changed: a hart already compares its clock with a stop point and nothing else, and a post is one more thing that moves the stop point.

A hart that is not executing (its part of the slice is done, or it sleeps in WFI, or it is itself waiting for others) counts as having acted, because it acts before it executes anything more. That is what keeps two harts that ask something of each other at once from waiting for each other, and what lets a slice end with requests still posted: the caller's thread carries them out, so that between slices nothing is on its way and a snapshot need not record any.

A store to code by one hart retires the compiled code at once but reaches another hart that is running it only at that hart's next check, a bounded number of instructions later. The architecture asks for no more: it lets a hart run stale instructions until it is fenced.

A remote fence of translations costs the caller a wait for every hart named to reach an instruction boundary. That is the wait the kernel would otherwise have made itself, for the same harts to take an interrupt.
