"""Explicit UIKit instance methods with receiver and control-state validation."""


class UIKitBridge:
    INSTANCE_METHODS = {
        "UIView": frozenset(("initWithFrame:", "setFrame:", "frame", "bounds", "center", "alpha", "setBounds:", "setCenter:", "setAlpha:",
                             "setHidden:", "setClipsToBounds:", "setUserInteractionEnabled:", "isHidden", "clipsToBounds", "isUserInteractionEnabled",
                             "setBackgroundColor:", "superview", "addSubview:", "removeFromSuperview", "bringSubviewToFront:", "sendSubviewToBack:")),
        "UILabel": frozenset(("setText:", "setTextColor:", "setNumberOfLines:", "numberOfLines", "setLineBreakMode:", "setTextAlignment:", "setFont:")),
        "UIControl": frozenset(("setEnabled:", "isEnabled", "addTarget:action:forControlEvents:")),
        "UIButton": frozenset(("setTitle:forState:", "setTitleColor:forState:", "titleForState:", "titleColorForState:", "currentTitle", "setFont:")),
        "UIWindow": frozenset(("setRootViewController:", "rootViewController", "makeKeyAndVisible")),
        "UIViewController": frozenset(("view",)),
        "UIScreen": frozenset(("bounds", "nativeBounds", "scale", "nativeScale")),
    }
    CLASS_METHODS = {
        "UIButton": frozenset(("buttonWithType:",)),
        "UIColor": frozenset(("colorWithRed:green:blue:alpha:", "whiteColor", "blackColor", "clearColor")),
        "UIFont": frozenset(("systemFontOfSize:", "boldSystemFontOfSize:")),
        "UIScreen": frozenset(("mainScreen",)),
    }

    def __init__(self, runtime):
        self.runtime = runtime

    def kind(self, receiver, name):
        return self.runtime.is_kind(receiver, self.runtime.native_class(name))

    def responds(self, receiver, selector, instances=False):
        runtime = self.runtime
        is_class = receiver in runtime.classes and not instances
        table = self.CLASS_METHODS if is_class else self.INSTANCE_METHODS
        address = receiver if receiver in runtime.classes else runtime.class_of(receiver)
        visited = set()
        while address in runtime.classes and address not in visited:
            visited.add(address)
            info = runtime.classes[address]
            if selector in table.get(info["name"], ()):
                return True
            address = info["super"]
        return False

    def color(self, address):
        if not address:
            return None
        if not self.kind(address, "UIColor"):
            raise RuntimeError("UIKit color argument must be UIColor or nil")
        return self.runtime.objects[address]["color"]

    @staticmethod
    def control_state(value):
        if value not in (0, 2):
            raise RuntimeError(f"Unsupported UIButton control state: 0x{value:x}")
        return value

    @staticmethod
    def update_button(obj):
        state = 0 if obj["enabled"] else 2
        titles = obj.get("titles", {})
        colors = obj.get("title_colors", {})
        obj["text"] = titles.get(state, titles.get(0, ""))
        obj["textColor"] = colors.get(state, colors.get(0, "#ffffff"))

    def handle(self, receiver, selector, args, is_class):
        runtime = self.runtime
        obj = runtime.objects.get(receiver)
        if is_class or obj is None or not self.responds(receiver, selector):
            return False
        result = 0
        if selector in ("setTitle:forState:", "setTitleColor:forState:", "titleForState:", "titleColorForState:", "currentTitle"):
            if not self.kind(receiver, "UIButton"):
                return False
            if selector == "currentTitle":
                result = runtime.string_object(obj["text"]) if obj["text"] else 0
            elif selector in ("titleForState:", "titleColorForState:"):
                state = self.control_state(args[2])
                values = obj.get("titles" if selector == "titleForState:" else "title_color_refs", {})
                value = values.get(state, values.get(0))
                result = runtime.string_object(value) if selector == "titleForState:" and value is not None else value or 0
            else:
                state = self.control_state(args[3])
                if selector == "setTitle:forState:":
                    values = obj.setdefault("titles", {})
                    if args[2]:
                        values[state] = runtime.string(args[2])
                    else:
                        values.pop(state, None)
                else:
                    color = self.color(args[2])
                    values, references = obj.setdefault("title_colors", {}), obj.setdefault("title_color_refs", {})
                    if color is None:
                        values.pop(state, None)
                        references.pop(state, None)
                    else:
                        values[state], references[state] = color, args[2]
                self.update_button(obj)
        elif selector in ("setEnabled:", "isEnabled", "addTarget:action:forControlEvents:"):
            if not self.kind(receiver, "UIControl"):
                return False
            if selector == "isEnabled":
                result = obj["enabled"]
            elif selector == "setEnabled:":
                obj["enabled"] = bool(args[2])
                if self.kind(receiver, "UIButton"):
                    self.update_button(obj)
            else:
                if args[4] != 64:
                    raise RuntimeError("Only UIControlEventTouchUpInside is implemented")
                obj["action"] = (args[2], runtime.cstring(args[3]))
        elif selector in ("setText:", "setTextColor:", "setNumberOfLines:", "numberOfLines", "setLineBreakMode:", "setTextAlignment:"):
            if not self.kind(receiver, "UILabel"):
                return False
            if selector == "setText:":
                obj["text"] = runtime.string(args[2])
            elif selector == "setTextColor:":
                obj["textColor"] = self.color(args[2]) or "#000000"
            elif selector == "setNumberOfLines:":
                value = args[2] if args[2] < 1 << 63 else args[2] - (1 << 64)
                if value < 0:
                    raise RuntimeError("UILabel numberOfLines cannot be negative")
                obj["numberOfLines"] = value
            elif selector == "numberOfLines":
                result = obj["numberOfLines"]
            elif selector == "setLineBreakMode:":
                if args[2] not in (0, 4):
                    raise RuntimeError("Only word wrapping and truncating tail are implemented")
                obj["lineBreakMode"] = args[2]
            else:
                if args[2] not in (0, 1, 2):
                    raise RuntimeError("Only left, center and right text alignment are implemented")
                obj["textAlignment"] = args[2]
        elif selector == "setFont:":
            if not (self.kind(receiver, "UILabel") or self.kind(receiver, "UIButton")):
                return False
            if args[2] and not self.kind(args[2], "UIFont"):
                raise RuntimeError("UIKit font argument must be UIFont or nil")
            obj["font"] = runtime.objects[args[2]]["font"] if args[2] else (17, False)
        elif selector in ("setRootViewController:", "rootViewController", "makeKeyAndVisible"):
            if not self.kind(receiver, "UIWindow"):
                return False
            if selector == "setRootViewController:":
                if args[2] and not self.kind(args[2], "UIViewController"):
                    raise RuntimeError("UIWindow rootViewController must be UIViewController or nil")
                obj["rootViewController"] = args[2]
            elif selector == "rootViewController":
                result = obj.get("rootViewController", 0)
            else:
                runtime.window = receiver
                obj["hidden"] = False
        elif selector == "view":
            if not self.kind(receiver, "UIViewController"):
                return False
            if "view" not in obj:
                raise RuntimeError("Guest UIViewController view loading lifecycle is not yet implemented")
            result = obj["view"]
        elif selector in ("initWithFrame:", "setFrame:", "frame", "bounds", "center", "alpha", "setBounds:", "setCenter:", "setAlpha:",
                          "setHidden:", "setClipsToBounds:", "setUserInteractionEnabled:", "isHidden", "clipsToBounds", "isUserInteractionEnabled",
                          "setBackgroundColor:", "superview", "addSubview:", "removeFromSuperview", "bringSubviewToFront:", "sendSubviewToBack:"):
            if not self.kind(receiver, "UIView"):
                return False
            doubles = runtime.double_args()
            if selector in ("initWithFrame:", "setFrame:"):
                runtime.set_frame(obj, doubles[:4])
                result = receiver if selector.startswith("init") else 0
            elif selector in ("frame", "bounds", "center", "alpha"):
                if selector == "center":
                    x, y, width, height = obj["frame"]
                    values = (x + width / 2, y + height / 2)
                else:
                    values = (obj["alpha"],) if selector == "alpha" else obj[selector]
                runtime.return_doubles(values)
                return True
            elif selector == "setBounds:":
                x, y, width, height = obj["frame"]
                runtime.set_frame(obj, (x + (width - doubles[2]) / 2, y + (height - doubles[3]) / 2, *doubles[2:4]))
                obj["bounds"] = tuple(doubles[:4])
            elif selector == "setCenter:":
                width, height = obj["frame"][2:]
                runtime.set_frame(obj, (doubles[0] - width / 2, doubles[1] - height / 2, width, height))
            elif selector == "setAlpha:":
                obj["alpha"] = max(0.0, min(1.0, doubles[0]))
            elif selector in ("setHidden:", "setClipsToBounds:", "setUserInteractionEnabled:"):
                obj[selector[3].lower() + selector[4:-1]] = bool(args[2])
            elif selector in ("isHidden", "clipsToBounds", "isUserInteractionEnabled", "superview"):
                key = {"isHidden": "hidden", "isUserInteractionEnabled": "userInteractionEnabled"}.get(selector, selector)
                result = obj[key]
            elif selector == "setBackgroundColor:":
                obj["backgroundColor"] = self.color(args[2])
            elif selector == "addSubview:":
                if not args[2] or not self.kind(args[2], "UIView"):
                    raise RuntimeError("UIView child must be a non-nil UIView")
                runtime.add_view(receiver, args[2])
            elif selector == "removeFromSuperview":
                runtime.detach_view(receiver)
            else:
                if args[2] in obj["children"]:
                    obj["children"].remove(args[2])
                    obj["children"].insert(len(obj["children"]) if selector.startswith("bring") else 0, args[2])
        else:
            return False
        runtime.return_integer(result)
        return True
