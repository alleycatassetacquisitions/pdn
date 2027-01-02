### Introduction

Thank you for your interest in contributing to the **Portable Data Node (PDN)** projects. Alleycat Asset Acquisitions (AAA) is excited to involve passionate community members in helping build an immersive, high-octane gaming experience, particularly with the technological integration of the PDNs into LARP events like Neotropolis. Whether you're here to suggest new content, help with development, or contribute ideas for our Cyberpunk LARP universe, this guide will help you understand how to contribute effectively.

### How You Can Contribute

1. **Code Contributions**: Help improve the PDN software by contributing to the firmware, creating new features, optimizing the codebase, or squashing bugs.
2. **Hardware Enhancements**: Suggest and implement new hardware integrations that can expand the capabilities of the PDN devices.
3. **Firmware Updates & Testing**: Assist in testing and debugging the PDN firmware on ESP32/ESP8266 platforms and help develop user-friendly update processes.
4. **Documentation**: Help expand and improve the project’s documentation, making it easier for new contributors to get started and users to manage their PDNs.
5. **Feature Suggestions & Bug Reports**: Provide feedback and ideas for enhancing the PDN’s functionality in the game, or report any bugs you encounter.
6. **Game Mechanics & Rules Development**: Propose new gameplay mechanics that can be integrated into the PDN software, ensuring that they are balanced and enhance the player experience.

### Getting Started

Before contributing, please ensure that you follow these steps:

1. **Familiarize Yourself with the Project**: Review the codebase in the repository and the project’s documentation (including this file, the `README.md`, and any relevant `wiki` pages). Understanding how the PDN firmware works will help you contribute more effectively.
   
2. **Set Up Your Development Environment**: Follow the instructions in the `README.md` to set up PlatformIO and any necessary dependencies on your local machine. Ensure you can build and flash the firmware onto an ESP32/ESP8266 device.

3. **Join Our Community**: [Join us on Discord!](https://discord.gg/6XGTCbKkUy)

### Architecture in Practice

#### Where decisions live

Link the authoritative design revision from the issue. Record why the device needs to change, which decisions are agreed and who can resolve any open questions. A regression test shows what the firmware does today; it does not decide what the firmware should do next.

[OpenSpec](openspec/specs) describes the firmware contract. If the agreed design differs from that contract, explain the difference in the change proposal. Put observable behavior in the spec and implementation tradeoffs in the design.

#### Common activity lifecycle

Use this sequence as a guide when designing a PDN activity:

**Idle → Connection → Countdown → Match → Results → Idle**

| Phase | Responsibility |
| --- | --- |
| Idle | Detect an opportunity to participate. |
| Connection | Identify participants, negotiate roles and confirm readiness. |
| Countdown | Show players when to act. |
| Match | Run the activity and collect player input. |
| Results | Resolve the outcome, show feedback and return to idle. |

These phases describe responsibilities, not required screens or states. Skip, combine, repeat or subdivide them to fit the activity. For example, a tournament can repeat Countdown and Match for each pairing before showing final standings. Express that flow in the existing state machine rather than adding empty states or a separate phase tracker.

#### Behavior follows lifecycle

Before adding a manager, a flag, or a `getCurrentState()` check, ask which existing state owns the action. The state machine selects the active state and handles transitions. Let that state decide how to respond while it is mounted.

For example, a Duel invitation can reach the radio while a player is viewing results. Keep the radio listener running, but let `Idle` register for invitations in `onStateMounted` and unregister in `onStateDismounted`. With no subscriber, do not accept the Duel. The protocol can still reject an invalid invitation.

- **States** own gameplay actions and request transitions through the state map. Do not mirror the active state in a manager.
- **Domain managers** own shared facts and rules, such as whether the player is a posse champion. Keep peer and packet validation separate from the decision to participate.
- **Device and transport** provide hardware access and message delivery. `RemoteDeviceCoordinator` owns jack detection and topology. Use its peer information rather than replacing its serial byte callbacks.
- **`GameSession`** wires shared managers together and keeps them alive across app transitions. If work must outlive a state, explain which transitions it spans and which component stops it.

For each state-specific action, test the same valid event before mount, while mounted, after dismount, and after remount. Expect no action outside the state and exactly one action per event while mounted, including after remount. Check the observable effect, not just whether a callback was registered.

#### Shared decisions and delivery

Give each decision one owner. Pass its result to other components rather than having them reconstruct it independently. For example, a display can show a score without keeping a second scoring ledger.

Separate creating a record from delivering it. A retry sends the original record, even if the active player or screen has changed.

#### Prefer events over polling

When a component knows something changed, have it notify consumers rather than making them check a getter every tick. On mount, read or replay current facts, such as which jacks are connected. Do not replay past actions, such as a button press meant for the previous state.

Schedule time-dependent work explicitly. For example, a disconnect can start a deadline that a reconnect cancels. If a source cannot notify consumers, document why sampling is necessary and how you chose the interval.

### Contribution Workflow

1. **Scope the change**: Start from the existing issue when possible. Use a fresh branch from updated `main` for each independent fix or feature. Keep unrelated changes, personal rig tools, credentials and raw captures out of the PR. A separate Git worktree keeps local experiments out of the build.

2. **Develop Locally**: Set up your development environment using PlatformIO (see the `README.md` for details) and develop your feature or bug fix locally. Enable the style hook with `git config core.hooksPath hooks`. It runs `scripts/check_style.py` against the staged diff of each commit and prints what it finds without blocking the commit. For the full set of checks install clang-format and clang-tidy (version 18, which is what the `style` CI job pins — a different major reflows differently and will disagree with it) and generate a compile database with `pio run -e native_cli -t compiledb` (which needs the `wifi_credentials.ini` copy from the README first); without them the script skips the checks those feed and reports the rest. Pass `--strict` (or set `CHECK_STYLE_STRICT`) to exit non-zero on a finding or when a required tool or `compile_commands.json` is missing; that is how the `style` CI job runs it, with `--base` so it checks the pull request's diff rather than the index. On native Windows, install LLVM clang tools for `clang-format` / `clang-tidy`; the script adds MinGW system include paths when the compile database uses MSYS g++ (typical for `native_cli`).

3. **Test your changes**: Reproduce bugs before fixing them. Run the affected native tests, including callers, and build the affected targets. For stateful tests, repeat in shuffled order and report the seed. Verify timing, radio, power and display behavior on representative hardware when relevant. Report the firmware revision, setup and observed results. Justify new limits with protocol constraints or measurements. If a change affects deployed devices, explain how they can upgrade and how you verified that path.

4. **Submit a Pull Request**: Once your contribution is ready, commit your changes and push them to your fork. Open a pull request (PR) on the main repository for review. Provide a clear description of the changes made and link to any related issues. **Note**: Do not commit `wifi_credentials.ini` - the CI/CD pipeline automatically creates this file with dummy values for automated builds.

5. **Code Review & Feedback**: A maintainer will review your PR and may provide feedback or request changes. Be open to collaborating and making any necessary adjustments to ensure your contribution aligns with the project’s standards.

6. **Approval & Integration**: Once your changes are approved, they will be merged into the main branch and may be included in a future release.

### Standards & Requirements

- **Originality**: All contributions must be original and not violate any copyright laws. Do not submit plagiarized content.
   
- **Coding Guidelines**: Follow the coding standards in the repository. Use meaningful variable names, document your code where appropriate, and ensure your changes do not introduce unnecessary complexity.
   
- **Testing**: Any code contributions should be accompanied by tests to ensure functionality. Use the files in the `test/` folder as a guide for writing new test cases.
   
- **Collaboration**: Be respectful and open to feedback when collaborating with other contributors. We are all working toward the same goal of improving the PDN experience.

### Bug Reporting

If you encounter any issues with the PDN software, here’s how you can report bugs effectively:

- Provide a clear and detailed description of the bug, including the firmware version and any hardware details.
- Include steps to reproduce the issue and any logs from PlatformIO or other relevant sources.
- Attach any relevant screenshots or video clips, if applicable.
- Suggest possible solutions or workarounds, if you have any ideas.

### Code of Conduct

All contributors are expected to adhere to the following standards:

- **Be Respectful**: Treat others with kindness and professionalism.
- **Constructive Feedback**: When providing feedback, aim to be constructive and helpful.
- **Inclusive Environment**: We are committed to providing a welcoming space for everyone, regardless of background, gender, ethnicity, or experience level.

### Licensing & Ownership

By submitting your contribution, you agree that Alleycat Asset Acquisitions has the right to use, modify, and distribute your content in any form within the PDN Project. You will retain credit as the original creator.
